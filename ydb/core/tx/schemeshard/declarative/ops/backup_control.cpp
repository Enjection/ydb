#include "backup_common.h"

#include <ydb/core/tx/schemeshard/declarative/declared.h>

#include <ydb/core/base/test_failure_injection.h>

#include <util/generic/algorithm.h>
#include <util/generic/guid.h>

// Control parts: they have no path of their own, the target of the transaction is the backup collection.
// Each one keeps the record of a long operation.

namespace NKikimr::NSchemeShard {

namespace {

using namespace NDecl;

bool HasInjectedFailure(EInjectedFailureType failure) {
    return AppData()->HasInjectedFailure(static_cast<ui64>(failure));
}

struct TCreateFullBackupOp {
    static constexpr TPartDesc Desc{
        .Name = "TCreateFullBackupOp",
        .Type = TTxState::TxCreateFullBackupOp,
        .Kind = EKind::Own,
    };
    // Does not wait for the copies: the record is finished when the whole request is done.
    using TSteps = TChain<NStep::TPlan<>, NStep::TDoneUnlocked>;

    static void Resolve(TCheckContext& c) {
        c.Target = c.Resolve(c.Tx.GetWorkingDir());
    }

    static TChecked<> Check(const TCheckContext& c) {
        const auto id = ui64(c.Id.GetTxId());
        if (c.SS.FullBackups.contains(id)) {
            return TRefusal{NKikimrScheme::StatusAlreadyExists,
                TStringBuilder() << "Full backup with id " << id << " already exists"};
        }

        const auto checks = c.Target.Check();
        checks
            .IsResolved()
            .NotDeleted()
            .NotUnderDeleting()
            .IsBackupCollection();
        if (!checks) {
            return TRefusal::From(checks);
        }

        if (const auto* otherId = c.SS.BCPathToFullBackup.FindPtr(c.Target->PathId)) {
            const auto* other = c.SS.FullBackups.FindPtr(*otherId);
            if (other && !(*other)->IsFinished()) {
                return TRefusal{NKikimrScheme::StatusMultipleModifications, TStringBuilder()
                    << "Another full backup is already in progress on this collection"
                    << " (existing id " << *otherId << ")"};
            }
        }
        return TNothing{};
    }

    static void Apply(TApplyContext& c, TNothing&) {
        const auto id = ui64(c.Id.GetTxId());
        const auto collectionId = c.PathId();
        c.CreateTx(Desc.Type, collectionId);

        TFullBackupInfo::TPtr info = new TFullBackupInfo(id, c.Target->DomainPathId);
        info->State = TFullBackupInfo::EState::Transferring;
        info->BackupCollectionPathId = collectionId;
        info->StartTime = TAppData::TimeProvider->Now();
        info->ExpectedItemCount = c.Tx.GetCreateFullBackupOp().GetExpectedItemCount();
        if (c.Propose.UserToken) {
            info->UserSID = c.Propose.UserToken->GetUserSID();
        }

        c.Changes.OnUndo([id, collectionId, before = c.SS.BCPathToFullBackup.Value(collectionId, 0)](TSchemeShard& ss) {
            ss.FullBackups.erase(id);
            if (before) {
                ss.BCPathToFullBackup[collectionId] = before;
            } else {
                ss.BCPathToFullBackup.erase(collectionId);
            }
        });
        c.SS.FullBackups[id] = info;
        c.SS.BCPathToFullBackup[collectionId] = id;
        c.Changes.Rows([id](TSchemeShard& ss, NIceDb::TNiceDb& db) { ss.PersistFullBackup(db, id); });

        // The end of this request finishes the record.
        c.OnComplete.Send(c.SS.SelfId(), new TEvSchemeShard::TEvNotifyTxCompletion(id));
    }

    static void OnForceDrop(TStepContext& c) {
        const auto* found = c.SS.FullBackups.FindPtr(ui64(c.Id.GetTxId()));
        if (!found || (*found)->State != TFullBackupInfo::EState::Transferring) {
            return;
        }
        c.Changes.Rows([info = *found](TSchemeShard& ss, NIceDb::TNiceDb& db) {
            for (auto& [_, item] : info->Items) {
                if (item.State == TFullBackupInfo::TItem::EState::Transferring) {
                    item.State = TFullBackupInfo::TItem::EState::Failed;
                }
            }
            info->State = TFullBackupInfo::EState::Failed;
            info->EndTime = TAppData::TimeProvider->Now();
            info->FinalIssues = "force-dropped";
            ss.PersistFullBackup(db, *info);
            ss.BCPathToFullBackup.erase(info->BackupCollectionPathId);
        });
    }
};

struct TCreateLongIncrementalBackupOp {
    static constexpr TPartDesc Desc{
        .Name = "TCreateLongIncrementalBackupOp",
        .Type = TTxState::TxCreateLongIncrementalBackupOp,
        .Kind = EKind::Own,
    };
    using TSteps = TChain<NStep::TPlan<>, NStep::TDoneUnlocked>;

    static void Resolve(TCheckContext& c) {
        c.Target = c.Resolve(c.Tx.GetWorkingDir());
    }

    static TChecked<> Check(const TCheckContext& c) {
        const auto id = ui64(c.Id.GetTxId());
        if (c.SS.IncrementalBackups.contains(id)) {
            return TRefusal{NKikimrScheme::StatusAlreadyExists,
                TStringBuilder() << "Incremental backup with id " << id << " is already exist"};
        }

        const auto checks = c.Target.Check();
        checks
            .IsResolved()
            .NotDeleted()
            .NotUnderDeleting()
            .IsCommonSensePath()
            .IsLikeDirectory();
        if (!checks) {
            return TRefusal::From(checks);
        }
        return TNothing{};
    }

    static void Apply(TApplyContext& c, TNothing&) {
        const auto id = ui64(c.Id.GetTxId());
        c.CreateTx(Desc.Type, c.PathId());

        TIncrementalBackupInfo::TPtr info = new TIncrementalBackupInfo(id, c.Target->DomainPathId);
        info->State = TIncrementalBackupInfo::EState::Transferring;
        info->StartTime = TAppData::TimeProvider->Now();
        for (const auto& stream : c.Tx.GetCreateLongIncrementalBackupOp().GetStreamPathIds()) {
            const auto pathId = TPathId::FromProto(stream);
            info->Items[pathId] = {.PathId = pathId, .State = TIncrementalBackupInfo::TItem::EState::Transferring};
        }
        if (c.Propose.UserToken) {
            info->UserSID = c.Propose.UserToken->GetUserSID();
        }

        c.Changes.OnUndo([id](TSchemeShard& ss) { ss.IncrementalBackups.erase(id); });
        c.SS.IncrementalBackups[id] = info;
        c.Changes.Rows([id](TSchemeShard& ss, NIceDb::TNiceDb& db) { ss.PersistIncrementalBackup(db, id); });
    }
};

constexpr TStringBuf CopyTableBarrier = "CopyTableBarrier";
constexpr TStringBuf DoneBarrier = "DoneBarrier";

// The full backup is copied: the increments are applied by the long operation.
struct TStartRestore {
    static void Run(TStepContext& c) {
        const auto* op = c.SS.LongIncrementalRestoreOps.FindPtr(TOperationId(c.Id.GetTxId(), 0));
        if (!op || HasInjectedFailure(EInjectedFailureType::DisableIncrementalRestoreAutoSwitchingToReadyStateForTests)) {
            return;
        }
        const auto& names = op->GetIncrementalBackupTrimmedNames();
        c.Operation.OnComplete.Send(c.SS.SelfId(),
            new TEvPrivate::TEvRunIncrementalRestore(c.PathId(), c.Id, TVector<TString>(names.begin(), names.end())));
    }
};

struct TCreateRestoreOpControlPlane {
    static constexpr TPartDesc Desc{
        .Name = "TCreateRestoreOpControlPlane",
        .Type = TTxState::TxCreateLongIncrementalRestoreOp,
        .Kind = EKind::Own,
    };
    using TSteps = TChain<
        NStep::TPlan<>,
        NStep::TBarrier<TTxState::CopyTableBarrier, CopyTableBarrier>,
        NStep::TBarrier<TTxState::Done, DoneBarrier, TStartRestore>>;

    static TString CollectionName(const TTxTransaction& tx) {
        return JoinPath({tx.GetWorkingDir(), tx.GetRestoreBackupCollection().GetName()});
    }

    static void Resolve(TCheckContext& c) {
        c.Target = c.Resolve(CollectionName(c.Tx));
    }

    static TChecked<> Check(const TCheckContext& c) {
        if (HasInjectedFailure(EInjectedFailureType::LateBackupCollectionNotFound)
            || !c.Target.IsResolved() || !c.SS.BackupCollections.contains(c.Target->PathId))
        {
            return TRefusal{NKikimrScheme::StatusPathDoesNotExist, "Backup collection not found: " + CollectionName(c.Tx)};
        }
        return TNothing{};
    }

    static void Apply(TApplyContext& c, TNothing&) {
        c.CreateTx(Desc.Type, c.PathId());
        c.Changes.LockPath(c.PathId(), NKikimrSchemeOp::EPathStateOutgoingIncrementalRestore);

        const auto txId = ui64(c.Id.GetTxId());
        TGUID guid; // from the transaction id, so that tests can repeat it
        guid.dw[0] = static_cast<ui32>(txId);
        guid.dw[1] = static_cast<ui32>(txId >> 32);
        guid.dw[2] = static_cast<ui32>(txId ^ 0xDEADBEEF);
        guid.dw[3] = static_cast<ui32>((txId ^ 0xCAFEBABE) >> 32);

        const auto chain = NBackup::FindBackupChain(c.Target);
        NKikimrSchemeOp::TLongIncrementalRestoreOp op;
        op.SetTxId(txId);
        op.SetId(guid.AsGuidString());
        c.PathId().ToProto(op.MutableBackupCollectionPathId());
        for (const auto& entry : c.SS.BackupCollections.at(c.PathId())->Description.GetExplicitEntryList().GetEntries()) {
            if (entry.GetType() == NKikimrSchemeOp::TBackupCollectionDescription::TBackupEntry::ETypeTable) {
                op.AddTablePathList(entry.GetPath());
            }
        }
        op.SetFullBackupTrimmedName(NBackup::TrimmedName(chain.Full, NBackup::FullBackupSuffix));
        for (const auto& name : chain.Increments) {
            op.AddIncrementalBackupTrimmedNames(NBackup::TrimmedName(name, NBackup::IncrementalBackupSuffix));
        }

        const TOperationId restoreId(c.Id.GetTxId(), 0); // the record belongs to the whole request
        c.Changes.OnUndo([restoreId](TSchemeShard& ss) { ss.LongIncrementalRestoreOps.erase(restoreId); });
        c.SS.LongIncrementalRestoreOps[restoreId] = op;
        c.Changes.Rows([op](TSchemeShard& ss, NIceDb::TNiceDb& db) { ss.PersistLongIncrementalRestoreOp(db, op); });
    }
};

// The last request of a restore. Its lists of paths are not stored, so they come from the record of the restore.
struct TIncrementalRestoreFinalize {
    static constexpr TPartDesc Desc{
        .Name = "TIncrementalRestoreFinalizeOp",
        .Type = TTxState::TxIncrementalRestoreFinalize,
        .Kind = EKind::Own,
    };
    using TSteps = TChain<NStep::TPlan<>>; // without Done: the paths and the record change together

    static TChecked<> Check(const TCheckContext& c) {
        const auto restoreId = c.Tx.GetIncrementalRestoreFinalize().GetOriginalOperationId();
        if (!c.SS.IncrementalRestoreStates.contains(restoreId)) {
            return TRefusal{NKikimrScheme::StatusPreconditionFailed,
                TStringBuilder() << "Incremental restore state not found for operation: " << restoreId};
        }
        return TNothing{};
    }

    static void Apply(TApplyContext& c, TNothing&) {
        c.CreateTx(Desc.Type, c.SS.MakeLocalId(TLocalPathId(c.Tx.GetIncrementalRestoreFinalize().GetBackupCollectionPathId())));
    }

    static void Release(TStepContext& c, const TPath& path, std::initializer_list<NKikimrSchemeOp::EPathState> states) {
        if (path.IsResolved() && IsIn(states, path->PathState)) {
            c.Operation.OnComplete.ReleasePathState(c.Id, path->PathId, NKikimrSchemeOp::EPathStateNoChanges);
        }
    }

    static void ReleaseRestored(TStepContext& c, const TPath& table) {
        const auto states = {NKikimrSchemeOp::EPathStateIncomingIncrementalRestore};
        Release(c, table, states);
        if (!table.IsResolved()) {
            return;
        }
        for (const auto& [name, _] : table.Base()->GetChildren()) {
            const TPath index = table.Child(name);
            if (index.IsTableIndex()) {
                for (const auto& [implName, _] : index.Base()->GetChildren()) {
                    Release(c, index.Child(implName), states);
                }
            }
        }
    }

    static void ReleaseBackups(TStepContext& c, const NKikimrSchemeOp::TLongIncrementalRestoreOp& op, const TString& table) {
        TString error;
        const auto inBackup = NBackup::PathInBackup(c.Target, table, error);
        if (!inBackup) {
            return;
        }
        const auto release = [&](const TString& dir) {
            Release(c, TPath::Resolve(JoinPath({c.Target.PathString(), dir, inBackup}), &c.SS),
                {NKikimrSchemeOp::EPathStateOutgoingIncrementalRestore, NKikimrSchemeOp::EPathStateAwaitingOutgoingIncrementalRestore});
        };
        release(NBackup::FullBackupDirName(op.GetFullBackupTrimmedName()));
        for (const auto& name : op.GetIncrementalBackupTrimmedNames()) {
            release(NBackup::IncrementalBackupDirName(name));
        }
    }

    static void OnPlan(TStepContext& c) {
        const auto* found = c.SS.TxIdToIncrementalRestore.FindPtr(c.Id.GetTxId());
        if (!found) {
            return;
        }
        const auto restoreId = *found;
        if (const auto* op = c.SS.LongIncrementalRestoreOps.FindPtr(TOperationId(restoreId, 0))) {
            for (const auto& table : op->GetTablePathList()) {
                ReleaseRestored(c, TPath::Resolve(table, &c.SS));
                ReleaseBackups(c, *op, table);
            }
        }
        c.Changes.Rows([restoreId](TSchemeShard& ss, NIceDb::TNiceDb& db) {
            // The row stays for the client until the restore is forgotten.
            if (auto* state = ss.IncrementalRestoreStates.FindPtr(restoreId)) {
                TSchemeShard::PersistIncrementalRestoreTerminalState(&ss, db, restoreId, *state,
                    TIncrementalRestoreState::EState::Completed, static_cast<ui32>(Ydb::StatusIds::SUCCESS));
            }
            ss.LongIncrementalRestoreOps.erase(TOperationId(restoreId, 0));
            EraseNodesIf(ss.IncrementalRestoreOperationToState, [&](const auto& item) { return item.second == restoreId; });
        });
    }
};

} // namespace

DECL_PART_FACTORY(CreateNewFullBackupOp, TCreateFullBackupOp)
DECL_PART_FACTORY(CreateLongIncrementalBackupOp, TCreateLongIncrementalBackupOp)
DECL_PART_FACTORY(CreateLongIncrementalRestoreOpControlPlane, TCreateRestoreOpControlPlane)
DECL_PART_FACTORY(CreateIncrementalRestoreFinalize, TIncrementalRestoreFinalize)

} // namespace NKikimr::NSchemeShard
