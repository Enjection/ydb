#include <ydb/core/tx/schemeshard/declarative/ops/table_parts.h>

namespace NKikimr::NSchemeShard {

namespace {

using namespace NDecl;

// The new state of the index becomes the current one.
void ApplyIndexAlter(TStepContext& c) {
    c.Changes.Replace(c.PathId(), c.SS.Indexes.at(c.PathId())->AlterData);
}

TChecked<> CheckTableLock(const TCheckContext& c) {
    if (TString error; !c.SS.CheckLocks(c.Parent->PathId, c.Tx, error)) {
        return TRefusal{NKikimrScheme::StatusMultipleModifications, error};
    }
    return TNothing{};
}

void CheckLiveTable(const TPath::TChecker& checks) {
    checks
        .NotUnderDomainUpgrade()
        .IsAtLocalSchemeShard()
        .IsResolved()
        .NotDeleted()
        .NotUnderDeleting()
        .IsCommonSensePath()
        .IsTable();
}

struct TCreateIndex {
    static constexpr TPartDesc Desc{
        .Name = "TCreateTableIndex",
        .Type = TTxState::TxCreateTableIndex,
        .Kind = EKind::Create,
        .Target = NKikimrSchemeOp::EPathTypeTableIndex,
        .ParentElsewhere = true,
    };
    using TObject = TTableIndexInfo;
    using TSteps = TChain<NStep::TPlan<>, NStep::TDone>;

    static TString Name(const TTxTransaction& tx) {
        return tx.GetCreateTableIndex().GetName();
    }

    static void ParentRule(const TCheckContext& c, const TPath::TChecker& checks) {
        const auto& index = c.Tx.GetCreateTableIndex();
        const bool internal = c.Tx.GetInternal();
        CheckLiveTable(checks);
        if (!checks) {
            return;
        }

        // A new replica keeps its async index itself. An index added later must be built.
        const bool ofNewReplica = index.GetType() == NKikimrSchemeOp::EIndexTypeGlobalAsync && c.Parent.IsUnderCreating();
        if (!internal && !ofNewReplica) {
            checks.NotAsyncReplicaTable();
        }

        if (index.GetState() != NKikimrSchemeOp::EIndexStateReady) {
            checks.NotBackupTable(); // a backup can have an index, but not build one
        } else if (internal && TTableIndexInfo::IsLocalIndex(index.GetType())) {
            if (c.Parent.IsUnderOperation()) {
                checks.IsUnderTheSameOperation(c.Id.GetTxId());
            }
        } else {
            checks
                .IsUnderCreating(NKikimrScheme::StatusNameConflict)
                .IsUnderTheSameOperation(c.Id.GetTxId());
        }
    }

    static void TargetRule(const TCheckContext& c, const TPath::TChecker& checks) {
        if (c.Target.IsResolved()) {
            checks
                .IsResolved()
                .NotUnderDeleting()
                .FailOnExist(Desc.Target, !c.Tx.GetFailOnExist());
        } else {
            checks
                .NotEmpty()
                .NotResolved();
        }
        if (checks) {
            checks.PathsLimit();
            if (!c.Tx.GetInternal()) { // an index build can use reserved names
                checks.IsValidLeafName(c.UserToken);
            }
            checks.IsValidACL(c.Tx.GetModifyACL().GetDiffACL());
        }
    }

    static TChecked<TTableIndexInfo::TPtr> Check(const TCheckContext& c) {
        const auto& index = c.Tx.GetCreateTableIndex();
        if (index.GetType() == NKikimrSchemeOp::EIndexTypeGlobalHnsw && !c.SS.EnableHnswIndex) {
            const bool copyOfReadyIndex = c.Tx.GetInternal() && c.Parent.IsBackupTable()
                && index.GetState() == NKikimrSchemeOp::EIndexStateReady;
            if (!copyOfReadyIndex) {
                return TRefusal{NKikimrScheme::StatusPreconditionFailed, "HNSW index support is disabled (EnableHnswIndex)"};
            }
        }
        if (auto locked = CheckTableLock(c); auto* refusal = std::get_if<TRefusal>(&locked)) {
            return *refusal;
        }
        TString error;
        if (auto info = TTableIndexInfo::Create(index, error)) {
            return info;
        }
        return TRefusal{NKikimrScheme::StatusInvalidParameter, error};
    }

    static void Apply(TApplyContext& c, TTableIndexInfo::TPtr& info) {
        c.Changes.Create(c.PathId(), info);
    }

    static constexpr auto OnPlan = ApplyIndexAlter;
};

struct TAlterIndex {
    static constexpr TPartDesc Desc{
        .Name = "TAlterTableIndex",
        .Type = TTxState::TxAlterTableIndex,
        .Kind = EKind::Alter,
        .Target = NKikimrSchemeOp::EPathTypeTableIndex,
    };
    using TObject = TTableIndexInfo;
    using TSteps = TChain<NStep::TPlan<>, NStep::TDone>;

    static TString Name(const TTxTransaction& tx) {
        return tx.GetAlterTableIndex().GetName();
    }

    static void TargetRule(const TCheckContext& c, const TPath::TChecker& checks) {
        checks
            .IsResolved()
            .NotDeleted()
            .NotUnderDeleting()
            .IsTableIndex()
            .NotUnderOperation();
        if (!c.IsAllowedPrivateTables) {
            checks.IsCommonSensePath();
        }
    }

    static void ParentRule(const TCheckContext& c, const TPath::TChecker& checks) {
        CheckLiveTable(checks);
        if (!c.Tx.GetInternal()) {
            checks.NotAsyncReplicaTable();
        }
    }

    static constexpr auto Check = CheckTableLock;

    static void Apply(TApplyContext& c, TNothing&) {
        const auto& request = c.Tx.GetAlterTableIndex();
        auto next = c.Changes.Edit<TTableIndexInfo>(c.PathId()).CreateNextVersion();
        next->State = request.GetState();
        if (request.HasVectorIndexKmeansTreeDescription()) {
            next->SpecializedIndexDescription = request.GetVectorIndexKmeansTreeDescription();
        }
        if (request.HasHnswIndexDescription()) {
            next->SpecializedIndexDescription = request.GetHnswIndexDescription();
        }
    }

    static void OnPlan(TStepContext& c) {
        ApplyIndexAlter(c);
        c.Changes.ChildrenChanged(c.ParentPathId());
    }
};

// Only together with a part that changes or drops the table.
struct TDropIndex {
    static constexpr TPartDesc Desc{
        .Name = "TDropTableIndex",
        .Type = TTxState::TxDropTableIndex,
        .Kind = EKind::Drop,
        .Target = NKikimrSchemeOp::EPathTypeTableIndex,
        .Quiet = true,
    };
    using TObject = TTableIndexInfo;
    using TSteps = TChain<
        NStep::TPlan<>,
        NStep::TWaitPublication,
        NStep::TDropAtBarrier,
        NStep::TDone>;

    static void TargetRule(const TCheckContext&, const TPath::TChecker& checks) {
        checks
            .NotEmpty()
            .NotUnderDomainUpgrade()
            .IsAtLocalSchemeShard()
            .IsResolved()
            .NotDeleted()
            .IsTableIndex()
            .NotUnderDeleting()
            .NotUnderOperation();
    }

    static void ParentRule(const TCheckContext& c, const TPath::TChecker& checks) {
        checks
            .IsResolved()
            .NotDeleted()
            .IsTable()
            .IsUnderOperation()
            .IsUnderTheSameOperation(c.Id.GetTxId());
    }

    static TChecked<> Check(const TCheckContext&) {
        return TNothing{};
    }

    static void Apply(TApplyContext&, TNothing&) {
    }
};

struct TDropIndexNotice {
    static void Fill(TStepContext& c, NKikimrTxDataShard::TFlatSchemeTransaction& tx) {
        auto& notice = *tx.MutableDropIndexNotice();
        c.PathId().ToProto(notice.MutablePathId());
        notice.SetTableSchemaVersion(c.SS.Tables.at(c.PathId())->AlterVersion + 1);
        for (const auto& [_, childId] : c.Target.Base()->GetChildren()) {
            const auto child = c.SS.PathsById.at(childId);
            if (child->IsTableIndex() && child->PlannedToDrop()) {
                childId.ToProto(notice.MutableIndexPathId());
            }
        }
    }
};

// The table forgets its index.
struct TDropIndexAtTable {
    static constexpr TPartDesc Desc{
        .Name = "TDropIndexAtMainTable",
        .Type = TTxState::TxDropTableIndexAtMainTable,
        .Kind = EKind::Alter,
        .Target = NKikimrSchemeOp::EPathTypeTable,
    };
    using TObject = TTableInfo;
    using TSteps = TChain<
        NStep::TProposeToDataShards<TDropIndexNotice>,
        NStep::TPlan<NStep::EPlan::WithShards>,
        NStep::TWaitShards,
        NStep::TDone>;

    static TString Name(const TTxTransaction& tx) {
        return tx.GetDropIndex().GetTableName();
    }

    static void CheckTarget(const TCheckContext& c, const TPath::TChecker& checks) {
        if (!c.Tx.GetInternal()) {
            checks.NotAsyncReplicaTable();
        }
    }

    static TChecked<> Check(const TCheckContext& c) {
        const auto& name = c.Tx.GetDropIndex().GetIndexName();
        if (!name) {
            return TRefusal{NKikimrScheme::StatusInvalidParameter, "No index name present"};
        }
        if (TString error; !c.SS.CheckLocks(c.Target->PathId, c.Tx, error)) {
            return TRefusal{NKikimrScheme::StatusMultipleModifications, error};
        }
        const auto index = c.Target.Child(name);
        const auto checks = index.Check();
        TDropIndex::TargetRule(c, checks);
        if (!checks) {
            return TRefusal::From(checks);
        }
        return TNothing{};
    }

    static void Apply(TApplyContext& c, TNothing&) {
        WaitForSplits(c);
    }

    static void OnPlan(TStepContext& c) {
        const auto version = NextTableVersion(c).AlterVersion;
        c.Changes.Rows([id = c.PathId(), opId = c.Id, version, &operation = c.Operation](TSchemeShard& ss, NIceDb::TNiceDb& db) {
            NTableIndexVersion::SyncChildIndexVersions(ss.PathsById.at(id), ss.Tables.at(id), version, opId, operation, db, true);
        });
    }
};

} // namespace

DECL_PART_FACTORY(CreateNewTableIndex, TCreateIndex)
DECL_PART_FACTORY(CreateAlterTableIndex, TAlterIndex)
DECL_PART_FACTORY(CreateDropTableIndex, TDropIndex)
DECL_PART_FACTORY(CreateDropTableIndexAtMainTable, TDropIndexAtTable)

} // namespace NKikimr::NSchemeShard
