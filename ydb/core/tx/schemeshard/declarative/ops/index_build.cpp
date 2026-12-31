#include <ydb/core/tx/schemeshard/declarative/ops/table_parts.h>

#include <ydb/core/tx/schemeshard/index/index_build_info.h>

namespace NKikimr::NSchemeShard {

namespace {

using namespace NDecl;

constexpr const char* SnapshotName = "Snapshot0";

ui64 NextVersion(const TStepContext& c) {
    return c.SS.Tables.at(c.PathId())->AlterVersion + 1;
}

void CheckFreeTable(const TPath::TChecker& checks) {
    checks
        .NotEmpty()
        .NotUnderDomainUpgrade()
        .IsAtLocalSchemeShard()
        .IsResolved()
        .NotDeleted()
        .IsTable()
        .NotUnderDeleting()
        .NotUnderOperation();
}

TRefusal Refuse(const TCheckContext& c, NKikimrScheme::EStatus status, const TString& reason) {
    return {.Status = status, .Reason = reason, .PathId = c.Target->PathId};
}

std::optional<TRefusal> CheckLock(const TCheckContext& c) {
    if (TString error; !c.SS.CheckLocks(c.Target->PathId, c.Tx, error)) {
        return Refuse(c, NKikimrScheme::StatusMultipleModifications, error);
    }
    return std::nullopt;
}

struct TBuildStart {
    // The index that another part of this request creates.
    static void Fill(TStepContext& c, NKikimrTxDataShard::TFlatSchemeTransaction& tx) {
        auto& notice = *tx.MutableInitiateBuildIndex();
        c.PathId().ToProto(notice.MutablePathId());
        notice.SetSnapshotName(SnapshotName);
        notice.SetTableSchemaVersion(NextVersion(c));
        for (const auto& [name, childId] : c.Target.Base()->GetChildren()) {
            const auto child = c.SS.PathsById.at(childId);
            if (!child->IsTableIndex() || child->Dropped() || child->PlannedToDrop()) {
                continue;
            }
            const auto index = c.SS.Indexes.at(childId);
            if (index->State == NKikimrSchemeOp::EIndexStateInvalid) {
                c.SS.DescribeTableIndex(childId, name, index->AlterData, false, false, *notice.MutableIndexDescription());
            }
        }
    }
};

// The table keeps a snapshot for the scan and sends its changes to the new index.
struct TInitiateBuild {
    static constexpr TPartDesc Desc{
        .Name = "TInitializeBuildIndex",
        .Type = TTxState::TxInitializeBuildIndex,
        .Kind = EKind::Alter,
        .Target = NKikimrSchemeOp::EPathTypeTable,
    };
    using TObject = TTableInfo;
    using TSteps = TNoticeSteps<TBuildStart>;

    static TString Name(const TTxTransaction& tx) {
        return tx.GetInitiateBuildIndexMainTable().GetTableName();
    }

    static TChecked<> Check(const TCheckContext& c) {
        if (auto refusal = CheckLock(c)) {
            return *refusal;
        }
        NKikimrScheme::EStatus status;
        if (TString error; !c.SS.CanCreateSingleSnapshot(c.Target->PathId, c.Id.GetTxId(), status, error)) {
            return Refuse(c, status, error);
        }
        return TNothing{};
    }

    static void Apply(TApplyContext& c, TNothing&) {
        WaitForSplits(c);
        CreateSnapshot(c);
    }

    static void OnPlan(TStepContext& c) {
        PlanSnapshot(c);
        NextTableVersion(c);
    }
};

const TIndexBuildInfo* FindBuild(const TStepContext& c) {
    const auto* build = c.SS.IndexBuilds.FindPtr(TIndexBuildId(ui64(c.TxState.BuildIndexId)));
    return build && *build && (*build)->TablePathId == c.PathId() ? build->get() : nullptr;
}

// An implementation table has only its own snapshot, the main table can have those of the build.
TTxId BuildSnapshot(const TStepContext& c) {
    const auto* build = FindBuild(c);
    return build ? build->InitiateTxId : c.SS.GetSingleTableSnapshot(c.PathId());
}

// A vector index has a second snapshot of the main table, for the changes made during the build.
TTxId ExtraSnapshot(const TStepContext& c) {
    const auto* build = FindBuild(c);
    const auto* snapshots = c.SS.TablesWithSnapshots.FindPtr(c.PathId());
    if (build && build->IsBuildVectorIndex() && snapshots) {
        for (const auto& txId : *snapshots) {
            if (txId != build->InitiateTxId) {
                return txId;
            }
        }
    }
    return InvalidTxId;
}

struct TBuildEnd {
    static void Fill(TStepContext& c, NKikimrTxDataShard::TFlatSchemeTransaction& tx) {
        auto& notice = *tx.MutableFinalizeBuildIndex();
        c.PathId().ToProto(notice.MutablePathId());
        const auto snapshot = BuildSnapshot(c);
        notice.SetSnapshotTxId(ui64(snapshot));
        notice.SetSnapshotStep(ui64(c.SS.SnapshotsStepIds.at(snapshot)));
        if (const auto extra = ExtraSnapshot(c)) {
            notice.SetExtraSnapshotTxId(ui64(extra));
            notice.SetExtraSnapshotStep(ui64(c.SS.SnapshotsStepIds.at(extra)));
        }
        notice.SetTableSchemaVersion(NextVersion(c));
        notice.SetBuildIndexId(ui64(c.TxState.BuildIndexId));
        if (c.TxState.BuildIndexOutcome) {
            *notice.MutableOutcome() = *c.TxState.BuildIndexOutcome;
        }
    }
};

// The table drops the snapshots of the build, whatever its outcome is.
struct TFinalizeBuild {
    static constexpr TPartDesc Desc{
        .Name = "TFinalizeBuildIndex",
        .Type = TTxState::TxFinalizeBuildIndex,
        .Kind = EKind::Alter,
        .Target = NKikimrSchemeOp::EPathTypeTable,
    };
    using TObject = TTableInfo;
    using TSteps = TNoticeSteps<TBuildEnd>;

    static TString Name(const TTxTransaction& tx) {
        return tx.GetFinalizeBuildIndexMainTable().GetTableName();
    }

    static void TargetRule(const TCheckContext&, const TPath::TChecker& checks) {
        CheckFreeTable(checks);
    }

    static TChecked<> Check(const TCheckContext& c) {
        const auto& request = c.Tx.GetFinalizeBuildIndexMainTable();
        const auto pathId = c.Target->PathId;
        if (auto refusal = CheckLock(c)) {
            return *refusal;
        }
        if (request.HasExtraSnapshotTxId() && !c.SS.HasTableSnapshot(pathId, TTxId(request.GetExtraSnapshotTxId()))) {
            return Refuse(c, NKikimrScheme::StatusPathDoesNotExist, TStringBuilder() << "No extra snapshot with requested txId presents for table"
                << ", tableId:" << pathId
                << ", requested snapshotTxId: " << request.GetExtraSnapshotTxId());
        }
        if (!c.SS.HasTableSnapshot(pathId, TTxId(request.GetSnapshotTxId()))) {
            return Refuse(c, NKikimrScheme::StatusPathDoesNotExist, TStringBuilder() << "No snapshot with requested txId presents for table"
                << ", tableId:" << pathId
                << ", txId: " << c.Id.GetTxId()
                << ", requested snapshotTxId: " << request.GetSnapshotTxId());
        }
        return TNothing{};
    }

    static void Apply(TApplyContext& c, TNothing&) {
        const auto& request = c.Tx.GetFinalizeBuildIndexMainTable();
        c.TxState->BuildIndexId = TTxId(request.GetBuildIndexId());
        if (request.HasOutcome()) {
            c.TxState->BuildIndexOutcome = std::make_shared<NKikimrSchemeOp::TBuildIndexOutcome>(request.GetOutcome());
        }
        WaitForSplits(c);
    }

    static void OnPlan(TStepContext& c) {
        const auto snapshot = BuildSnapshot(c);
        const auto extra = ExtraSnapshot(c);
        RemoveSnapshot(c, snapshot);
        if (extra) {
            RemoveSnapshot(c, extra);
        }

        auto& table = NextTableVersion(c);
        for (auto& [columnId, column] : table.Columns) {
            if (!column.IsDropped() && column.IsBuildInProgress) {
                column.IsBuildInProgress = false;
                c.Changes.Rows([id = c.PathId(), columnId](TSchemeShard& ss, NIceDb::TNiceDb& db) {
                    ss.PersistTableFinishColumnBuilding(db, id, ss.Tables.at(id), columnId);
                });
            }
        }
        table.ResetDescriptionCache();
    }
};

struct TValidationStart {
    static void Fill(TStepContext& c, NKikimrTxDataShard::TFlatSchemeTransaction& tx) {
        auto& notice = *tx.MutablePrepareIndexValidation();
        c.PathId().ToProto(notice.MutableIndexId());
        notice.SetSnapshotName(SnapshotName);
        notice.SetTableSchemaVersion(NextVersion(c));
    }
};

// Shows the built rows of a unique index and takes a snapshot of them in one transaction.
struct TPrepareValidation {
    static constexpr TPartDesc Desc{
        .Name = "TPrepareIndexValidation",
        .Type = TTxState::TxPrepareIndexValidation,
        .Kind = EKind::Alter,
        .Target = NKikimrSchemeOp::EPathTypeTable,
    };
    using TObject = TTableInfo;
    using TSteps = TNoticeSteps<TValidationStart>;

    static TString Name(const TTxTransaction& tx) {
        return tx.GetPrepareIndexValidation().GetTableName();
    }

    static void TargetRule(const TCheckContext&, const TPath::TChecker& checks) {
        CheckFreeTable(checks);
        checks.IsInsideTableIndexPath();
    }

    static TChecked<> Check(const TCheckContext& c) {
        if (!c.Tx.GetInternal()) {
            return TRefusal{NKikimrScheme::StatusNameConflict, "PrepareIndexValidation is an internal operation"};
        }
        if (auto refusal = CheckLock(c)) {
            return *refusal;
        }
        const auto pathId = c.Target->PathId;
        if (!c.SS.Tables.at(pathId)->PartitionConfig().GetShadowData()) {
            return Refuse(c, NKikimrScheme::StatusPreconditionFailed, TStringBuilder() << "Shadow data is not enabled for table"
                << ", tableId:" << pathId
                << ", txId: " << c.Id.GetTxId());
        }
        if (c.SS.HasTableSnapshot(pathId)) {
            return Refuse(c, NKikimrScheme::StatusAlreadyExists, TStringBuilder() << "Snapshot with the same txId already present for table"
                << ", tableId:" << pathId
                << ", txId: " << c.Id.GetTxId());
        }
        return TNothing{};
    }

    static void Apply(TApplyContext& c, TNothing&) {
        WaitForSplits(c);
        CreateSnapshot(c);
    }

    static void OnPlan(TStepContext& c) {
        PlanSnapshot(c);
        const auto id = c.PathId();
        auto& table = c.Changes.Edit<TTableInfo>(id);
        table.AlterVersion += 1;
        table.MutablePartitionConfig().ClearShadowData();
        table.MutablePartitionConfig().MutableCompactionPolicy()->SetKeepEraseMarkers(false);
        c.Changes.Rows([id](TSchemeShard& ss, NIceDb::TNiceDb& db) { ss.PersistTableAltered(db, id, ss.Tables.at(id)); });
        c.Changes.ChildrenChanged(c.ParentPathId());
    }
};

} // namespace

DECL_PART_FACTORY(CreateInitializeBuildIndexMainTable, TInitiateBuild)
DECL_PART_FACTORY(CreateFinalizeBuildIndexMainTable, TFinalizeBuild)
DECL_PART_FACTORY(CreatePrepareIndexValidation, TPrepareValidation)

} // namespace NKikimr::NSchemeShard
