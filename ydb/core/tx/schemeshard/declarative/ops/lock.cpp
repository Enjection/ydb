#include <ydb/core/tx/schemeshard/declarative/declared.h>

namespace NKikimr::NSchemeShard {

namespace {

using namespace NDecl;

void CheckLockParent(const TCheckContext& c, const TPath::TChecker& checks) {
    checks
        .NotUnderDomainUpgrade()
        .IsAtLocalSchemeShard()
        .IsResolved()
        .NotDeleted()
        .NotUnderDeleting()
        .IsLikeDirectory();
    if (checks && !c.Parent.IsTableIndex()) {
        checks.IsCommonSensePath();
    }
}

void ResolveLocked(TCheckContext& c) {
    c.Parent = c.Resolve(c.Tx.GetWorkingDir());
    c.Target = c.Parent.Child(c.Tx.GetLockConfig().GetName());
}

// Splits that already run must end before the lock counts.
void WaitForSplits(TApplyContext& c) {
    if (!c.Target->IsTable()) {
        return;
    }
    for (const auto& split : c.SS.Tables.at(c.PathId())->GetSplitOpsInFlight()) {
        c.OnComplete.Dependence(split.GetTxId(), c.Id.GetTxId());
    }
}

// The path is locked for the time of the operation, but nothing is published.
void Begin(TApplyContext& c, TTxState::ETxType type) {
    c.Changes.LockPath(c.PathId(), NKikimrSchemeOp::EPathStateAlter);
    c.CreateTx(type, c.PathId());
    c.ResultPathId = c.PathId();
    WaitForSplits(c);
}

struct TCreateLock {
    static constexpr TPartDesc Desc{
        .Name = "TCreateLock",
        .Type = TTxState::TxCreateLock,
        .Kind = EKind::Own,
    };
    using TSteps = TChain<NStep::TPlan<>, NStep::TDone>;

    static constexpr auto Resolve = ResolveLocked;

    static TChecked<TTxId> Check(const TCheckContext& c) {
        if (!c.Tx.HasLockConfig()) {
            return TRefusal{NKikimrScheme::StatusInvalidParameter, "no locking config present"};
        }
        {
            const auto checks = c.Parent.Check();
            CheckLockParent(c, checks);
            checks.FailOnRestrictedCreateInTempZone();
            if (!checks) {
                return TRefusal::From(checks);
            }
        }
        {
            const auto checks = c.Target.Check();
            checks
                .IsAtLocalSchemeShard()
                .IsResolved()
                .NotDeleted()
                .NotUnderDeleting()
                .NotUnderOperation()
                .IsTable();
            if (checks && (!c.Tx.GetInternal() || !c.Target.IsImportingReplica())) {
                checks.NotAsyncReplicaTable();
            }
            if (checks && !c.Parent.IsTableIndex()) {
                checks.IsCommonSensePath();
            }
            if (!checks) {
                auto refusal = TRefusal::From(checks);
                if (c.Target.IsResolved()) {
                    refusal.PathId = c.Target->PathId;
                    refusal.CreateTxId = c.Target->CreateTxId;
                }
                return refusal;
            }
        }

        const auto pathId = c.Target->PathId;
        const auto& op = c.Tx.GetLockConfig();
        const auto owner = op.HasLockTxId() ? TTxId(op.GetLockTxId()) : c.Id.GetTxId();
        if (c.Target.LockedBy() == owner) {
            return TRefusal{NKikimrScheme::StatusAlreadyExists, TStringBuilder() << "path checks failed"
                << ", path already locked by this operation"
                << ", path: " << c.Target.PathString(), pathId};
        }
        if (TString error; !c.SS.CheckLocks(pathId, c.Tx, error)) {
            return TRefusal{NKikimrScheme::StatusMultipleModifications, error, pathId};
        }
        return owner;
    }

    static void Apply(TApplyContext& c, TTxId& owner) {
        Begin(c, Desc.Type);
        c.Changes.CreateLock(c.PathId(), owner);
    }
};

struct TDropLock {
    static constexpr TPartDesc Desc{
        .Name = "TDropLock",
        .Type = TTxState::TxDropLock,
        .Kind = EKind::Own,
    };
    using TSteps = TChain<NStep::TPlan<>, NStep::TDone>;

    static constexpr auto Resolve = ResolveLocked;

    static TChecked<TTxId> Check(const TCheckContext& c) {
        {
            const auto checks = c.Parent.Check();
            CheckLockParent(c, checks);
            if (!checks) {
                return TRefusal::From(checks);
            }
        }
        {
            const auto checks = c.Target.Check();
            checks
                .IsAtLocalSchemeShard()
                .IsResolved()
                .NotUnderDeleting();
            if (checks) {
                if (!c.Parent.IsTableIndex()) {
                    checks.IsCommonSensePath();
                }
                if (c.Target.IsUnderOperation()) {
                    checks.IsUnderTheSameOperation(c.Id.GetTxId());
                }
            }
            if (!checks) {
                auto refusal = TRefusal::From(checks);
                if (c.Target.IsResolved()) {
                    refusal.PathId = c.Target->PathId;
                    refusal.CreateTxId = c.Target->CreateTxId;
                }
                return refusal;
            }
        }

        const auto pathId = c.Target->PathId;
        const auto owner = TTxId(c.Tx.GetLockGuard().GetOwnerTxId());
        if (!owner) {
            return TRefusal{NKikimrScheme::StatusInvalidParameter, TStringBuilder() << "path checks failed"
                << ", lock owner tx id not set"
                << ", path: " << c.Target.PathString()};
        }
        if (!c.Target.IsLocked()) {
            return TRefusal{NKikimrScheme::StatusAlreadyExists, TStringBuilder() << "path checks failed"
                << ", path already unlocked"
                << ", path: " << c.Target.PathString(), pathId};
        }
        if (TString error; !c.SS.CheckLocks(pathId, c.Tx, error)) {
            return TRefusal{NKikimrScheme::StatusMultipleModifications, error, pathId};
        }
        return owner;
    }

    static void Apply(TApplyContext& c, TTxId& owner) {
        Begin(c, Desc.Type);
        c.Changes.RemoveLock(c.PathId(), owner);
        c.SS.ScheduleSplitMergeRevisit(c.Ctx); // a split may wait for this lock
    }
};

} // namespace

DECL_PART_FACTORY(CreateLock, TCreateLock)
DECL_PART_FACTORY(DropLock, TDropLock)

} // namespace NKikimr::NSchemeShard
