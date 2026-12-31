#include <ydb/core/tx/schemeshard/declarative/requests/drop_children.h>
#include <ydb/core/tx/schemeshard/declarative/requests/index_impl_tables.h>
#include <ydb/core/tx/schemeshard/index/index_build_info.h>

namespace NKikimr::NSchemeShard {

namespace {

using namespace NDecl;
using namespace NTableIndex;
using enum NKikimrScheme::EStatus;

using TRefused = std::optional<TRefusal>;

void CheckFreeTable(const TPath::TChecker& checks) {
    checks
        .IsAtLocalSchemeShard()
        .NotEmpty()
        .IsResolved()
        .NotDeleted()
        .IsTable()
        .NotUnderDeleting()
        .NotUnderOperation();
}

// All parts belong to the builder, which holds the lock of the table.
TTxTransaction Part(const TPlanContext& c, const TPath& workingDir, NKikimrSchemeOp::EOperationType type) {
    auto tx = TransactionTemplate(workingDir.PathString(), type);
    *tx.MutableLockGuard() = c.Tx.GetLockGuard();
    tx.SetInternal(c.Tx.GetInternal());
    return tx;
}

TTxTransaction InitiateTask(const TPlanContext& c, const TPath& table) {
    auto tx = Part(c, table.Parent(), NKikimrSchemeOp::ESchemeOpInitiateBuildIndexMainTable);
    tx.MutableInitiateBuildIndexMainTable()->SetTableName(table.LeafName());
    return tx;
}

TPlanned PlanBuildColumn(const TPlanContext& c) {
    if (!c.SS.EnableAddColumsWithDefaults) {
        return TRefusal{StatusPreconditionFailed, "Adding columns with defaults is disabled"};
    }
    const auto table = c.Resolve(c.Tx.GetInitiateColumnBuild().GetTable());
    const auto checks = table.Check();
    CheckFreeTable(checks);
    checks
        .NotAsyncReplicaTable()
        .IsCommonSensePath();
    if (!checks) {
        return TRefusal::From(checks);
    }
    TRequestPlan plan;
    plan.Add(DECL_PART(CreateInitializeBuildIndexMainTable), InitiateTask(c, table));
    return plan;
}

TPlanned PlanDropBuildColumn(const TPlanContext& c) {
    const auto& settings = c.Tx.GetDropColumnBuild().GetSettings();
    const auto table = c.Resolve(settings.GetTable());
    const auto checks = table.Check();
    CheckFreeTable(checks);
    checks.IsCommonSensePath();
    if (!checks) {
        return TRefusal::From(checks);
    }
    auto tx = TransactionTemplate(table.Parent().PathString(), NKikimrSchemeOp::ESchemeOpAlterTable);
    *tx.MutableLockGuard() = c.Tx.GetLockGuard();
    tx.MutableAlterTable()->SetName(table.LeafName());
    for (const auto& column : settings.Getcolumn()) {
        tx.MutableAlterTable()->AddDropColumns()->SetName(column.GetColumnName());
    }
    TRequestPlan plan;
    plan.Add(DECL_PART(CreateAlterTable), tx);
    return plan;
}

// A build of a new index, a rebuild in place (the tables stay), or an online rebuild:
// a new index with a temporary name next to the old one.
class TBuildIndex {
    const TPlanContext& C;
    const NKikimrSchemeOp::TIndexBuildConfig& Request;
    NKikimrSchemeOp::TIndexCreationConfig Index;
    const NKikimrSchemeOp::EIndexType Type;
    const bool IsVector;
    const bool Online;
    const bool InPlace;
    const bool ForReplication;
    const TPath Table;
    TTableInfo::TPtr Info;
    TTableColumns Columns;

    TPath IndexPath() const { return Table.Child(Index.GetName()); }
    bool Is(NKikimrSchemeOp::EIndexType type) const { return Type == type; }

    TRefused CheckRequest() const {
        if (auto refusal = CheckIndexType(C.SS, Index)) {
            return refusal;
        }
        if (Is(NKikimrSchemeOp::EIndexTypeGlobalUnique) && !C.SS.EnableAddUniqueIndex) {
            return TRefusal{StatusPreconditionFailed, "Adding a unique index to an existing table is disabled"};
        }
        if (Request.GetIsRebuild() && !IsVector) {
            return TRefusal{StatusPreconditionFailed, "REBUILD INDEX is only supported for vector indexes"};
        }
        if (!Table.IsResolved() || Table.IsDeleted() || !Table->IsTable()) {
            return TRefusal{StatusInvalidParameter, "Index parent must be a table"};
        }
        if (ForReplication && (!C.Tx.GetInternal() || !Table.IsAsyncReplicaTable()
            || !Is(NKikimrSchemeOp::EIndexTypeGlobal) || Request.GetIsRebuild()))
        {
            return TRefusal{StatusInvalidParameter, "Replication index creation requires an internal SYNC index on a replica"};
        }
        return std::nullopt;
    }

    TRefused CheckSource() const {
        const auto source = IndexPath();
        const auto checks = source.Check();
        checks
            .IsAtLocalSchemeShard()
            .IsResolved()
            .NotDeleted()
            .IsTableIndex()
            .NotUnderDeleting()
            .NotUnderOperation();
        if (!checks) {
            return TRefusal::From(checks);
        }
        if (C.SS.Indexes.at(source->PathId)->State != NKikimrSchemeOp::EIndexStateReady) {
            return TRefusal{StatusPreconditionFailed, "REBUILD INDEX requires a Ready index"};
        }
        return std::nullopt;
    }

    TRefused CheckIndexPath() const {
        const auto index = IndexPath();
        const auto checks = index.Check();
        checks.IsAtLocalSchemeShard();
        if (InPlace) {
            checks
                .IsResolved()
                .NotDeleted()
                .NotUnderDeleting()
                .NotUnderOperation();
        } else {
            if (index.IsResolved()) {
                checks
                    .IsResolved()
                    .NotUnderDeleting()
                    .FailOnExist(NKikimrSchemeOp::EPathTypeTableIndex, false);
            } else {
                checks
                    .NotEmpty()
                    .NotResolved();
            }
            if (!Online || !C.Tx.GetInternal()) {
                checks.IsValidLeafName(C.Operation.UserToken.Get());
            }
            auto counts = GetIndexObjectCounts(Index);
            if (counts.SequenceCount > 0 && Table.DomainInfo()->GetSequenceShards().empty()) {
                ++counts.IndexTableShards;
            }
            checks
                .PathsLimit(1 + counts.IndexTableCount + counts.SequenceCount)
                .DirChildrenLimit();
            if (!C.Tx.GetInternal()) {
                checks
                    .ShardsLimit(counts.IndexTableShards)
                    .PathShardsLimit(counts.ShardsPerPath);
            }
        }
        return checks ? std::nullopt : std::make_optional(TRefusal::From(checks));
    }

    TRefused CheckIndexCount() const {
        const auto limit = Table.DomainInfo()->GetSchemeLimits().MaxTableIndices;
        const ui64 count = C.SS.GetAliveChildren(Table.Base(), NKikimrSchemeOp::EPathTypeTableIndex) + 1;
        if (count > limit) {
            return TRefusal{StatusPreconditionFailed, TStringBuilder() << "indexes count has reached maximum value in the table"
                << ", children limit for dir in domain: " << limit
                << ", intention to create new children: " << count};
        }
        return std::nullopt;
    }

    TRefused PrepareIndex() {
        TString error;
        if (!InPlace && !MaybeEnableFulltextRowIdMode(Info, Table->GetChildren(), C.SS.Indexes.AsMap(), Index, error)) {
            return TRefusal{StatusInvalidParameter, error};
        }
        NKikimrScheme::EStatus status;
        if (!CommonCheck(Info, Index, Table.DomainInfo()->GetSchemeLimits(), false, Columns, status, error)) {
            return TRefusal{status, error};
        }
        return std::nullopt;
    }

    // Other indexes get the changes from the start. A vector index gets them after its main scan.
    void PlanIndexState(TRequestPlan& plan) const {
        const auto state = IsVector ? NKikimrSchemeOp::EIndexStateNotReady : NKikimrSchemeOp::EIndexStateWriteOnly;
        if (InPlace) {
            auto tx = Part(C, Table, NKikimrSchemeOp::ESchemeOpAlterTableIndex);
            auto& alter = *tx.MutableAlterTableIndex();
            alter.SetName(Index.GetName());
            alter.SetState(state);
            if (Is(NKikimrSchemeOp::EIndexTypeGlobalHnsw)) {
                *alter.MutableHnswIndexDescription() = Index.GetHnswIndexDescription();
            }
            *alter.MutableKeyColumnNames() = Index.GetKeyColumnNames();
            *alter.MutableDataColumnNames() = Index.GetDataColumnNames();
            plan.Add(DECL_PART(CreateAlterTableIndex), tx);
        } else {
            auto tx = Part(C, Table, NKikimrSchemeOp::ESchemeOpCreateTableIndex);
            auto& create = *tx.MutableCreateTableIndex();
            create = Index;
            create.SetType(Type);
            create.SetState(state);
            plan.Add(DECL_PART(CreateNewTableIndex), tx);
        }
    }

    void SetBuildPolicy(TVector<TImplTable>& tables) const {
        auto& first = tables.front().Table;
        if (IsVector) {
            if (Is(NKikimrSchemeOp::EIndexTypeGlobalHnsw) && Index.KeyColumnNamesSize() == 1) {
                ConfigureHnswPostingPartitions(Info, Index.GetHnswIndexDescription().GetSettings(),
                    GetHnswPostingPartitionLimit(*Table.DomainInfo(), first), tables[NTableIndex::NKMeans::PostingTablePosition].Table);
            }
            for (auto& impl : tables) {
                impl.Table.MutablePartitionConfig()->MutableCompactionPolicy()->SetKeepEraseMarkers(IsWrittenDuringBuild(impl));
            }
            return;
        }
        // A replica gets the rows by replication and needs no erase markers.
        first.MutablePartitionConfig()->MutableCompactionPolicy()->SetKeepEraseMarkers(!ForReplication);
        if (IsCompactFulltextIndex(Type) && !UserFulltextTable(Index).GetPartitionConfig().HasPartitioningPolicy()) {
            const auto limit = Table.DomainInfo()->GetSchemeLimits().MaxShardsInPath;
            first.MutablePartitionConfig()->MutablePartitioningPolicy()->SetMinPartitionsCount(
                Min<ui64>(Info->GetPartitionStore().size(), limit));
        }
    }

    // Queries read the other tables of a vector index already during the build.
    bool IsWrittenDuringBuild(const TImplTable& impl) const {
        return !IsVector || impl.Table.GetName() == NTableIndex::NKMeans::PostingTable;
    }

    void PlanImplTable(TRequestPlan& plan, TImplTable& impl) const {
        // The table can have the setting from the time when the flag was on.
        if (AppData()->FeatureFlags.GetEnableDataShardDetailedMetrics() && Info->HasDetailedMetricsSettings()) {
            *impl.Table.MutableDetailedMetricsSettings()->MutableConfigured() = Info->GetDetailedMetricsSettings();
        }
        // Changes that come during the build are newer than its rows: the rows are written to a shadow.
        if (!ForReplication && IsWrittenDuringBuild(impl)
            && (!Is(NKikimrSchemeOp::EIndexTypeGlobalUnique) || C.SS.EnableOnlineAddUniqueIndex))
        {
            impl.Table.MutablePartitionConfig()->SetShadowData(true);
        }
        if (ForReplication || (Info->IsImportingReplica() && HasReplicatedImplTables(Type))) {
            *impl.Table.MutableReplicationConfig() = Info->ReplicationConfig();
        }

        const auto indexPath = IndexPath().PathString();
        auto tx = TransactionTemplate(indexPath, ForReplication
            ? NKikimrSchemeOp::ESchemeOpCreateTable
            : NKikimrSchemeOp::ESchemeOpInitiateBuildIndexImplTable);
        tx.SetInternal(C.Tx.GetInternal());
        *tx.MutableCreateTable() = impl.Table;
        if (ForReplication) {
            plan.Add(DECL_PART(CreateNewTable), tx, impl.LocalSequences());
        } else {
            plan.Add(DECL_PART(CreateInitializeBuildIndexImplTable), tx, impl.LocalSequences());
        }

        if (impl.Sequence) {
            auto sequence = TransactionTemplate(indexPath + "/" + impl.Table.GetName(), NKikimrSchemeOp::ESchemeOpCreateSequence);
            sequence.SetInternal(C.Tx.GetInternal());
            *sequence.MutableSequence() = *impl.Sequence;
            plan.Add(DECL_PART(CreateNewSequence), sequence);
        }
    }

public:
    explicit TBuildIndex(const TPlanContext& c)
        : C(c)
        , Request(c.Tx.GetInitiateIndexBuild())
        , Index(Request.GetIndex())
        , Type(GetIndexType(Index))
        , IsVector(IsVectorIndex(Type))
        , Online(Request.GetIsRebuild() && Request.HasRebuildIndexName())
        , InPlace(Request.GetIsRebuild() && !Online)
        , ForReplication(Request.GetForReplication())
        , Table(c.Resolve(Request.GetTable()))
    {
    }

    TPlanned Plan() {
        if (auto refusal = CheckRequest()) {
            return *refusal;
        }
        Info = C.SS.Tables.at(Table->PathId);
        if (Online) {
            if (auto refusal = CheckSource()) {
                return *refusal;
            }
            Index.SetName(Request.GetRebuildIndexName());
        }
        if (auto refusal = CheckIndexPath()) {
            return *refusal;
        }
        if (!Request.GetIsRebuild()) {
            if (auto refusal = CheckIndexCount()) {
                return *refusal;
            }
        }
        if (auto refusal = PrepareIndex()) {
            return *refusal;
        }

        TRequestPlan plan;
        PlanIndexState(plan);
        plan.Add(DECL_PART(CreateInitializeBuildIndexMainTable), InitiateTask(C, Table));
        if (InPlace) {
            return plan; // the builder replaces the tables later
        }
        auto tables = CalcImplTables(Info, Info->PartitionConfig(), Index, Columns);
        SetBuildPolicy(tables);
        for (auto& impl : tables) {
            PlanImplTable(plan, impl);
        }
        return plan;
    }
};

TPlanned PlanBuildIndex(const TPlanContext& c) {
    return TBuildIndex(c).Plan();
}

// What apply and cancel have in common. TConfig: TApplyIndexBuild or TCancelIndexBuild.
template <class TConfig>
TRefused CheckBuiltTable(const TPlanContext& c, const TPath& table, const TConfig& config, const char* what) {
    const auto checks = table.Check();
    CheckFreeTable(checks);
    if (!checks) {
        return TRefusal::From(checks);
    }
    if (config.GetForReplication() && (!c.Tx.GetInternal() || !table.IsAsyncReplicaTable())) {
        return TRefusal{StatusInvalidParameter, TStringBuilder()
            << "Replication index " << what << " requires an internal operation on a replica"};
    }
    return std::nullopt;
}

TRefused CheckBuiltIndex(const TPath& index) {
    const auto checks = index.Check();
    checks
        .IsResolved()
        .NotDeleted()
        .IsTableIndex();
    return checks ? std::nullopt : std::make_optional(TRefusal::From(checks));
}

template <class TConfig>
TTxTransaction FinalizeTask(const TPlanContext& c, const TPath& table, const TConfig& config, bool twoSnapshots) {
    auto tx = Part(c, table.Parent(), NKikimrSchemeOp::ESchemeOpFinalizeBuildIndexMainTable);
    auto& op = *tx.MutableFinalizeBuildIndexMainTable();
    op.SetTableName(table.LeafName());
    op.SetSnapshotTxId(config.GetSnapshotTxId());
    op.SetBuildIndexId(config.GetBuildIndexId());
    if (const auto* snapshots = c.SS.TablesWithSnapshots.FindPtr(table->PathId); twoSnapshots && snapshots) {
        for (const auto& txId : *snapshots) {
            if (ui64(txId) != config.GetSnapshotTxId()) {
                op.SetExtraSnapshotTxId(ui64(txId));
                break;
            }
        }
    }
    return tx;
}

TPlanned PlanApplyBuild(const TPlanContext& c) {
    const auto& config = c.Tx.GetApplyIndexBuild();
    const auto table = c.Resolve(config.GetTablePath());
    if (auto refusal = CheckBuiltTable(c, table, config, "finalization")) {
        return *refusal;
    }

    TRequestPlan plan;
    const bool isVector = config.HasVectorIndexKmeansTreeDescription();
    auto finalize = FinalizeTask(c, table, config, isVector);
    if (config.GetIndexName().empty()) { // a build of columns
        plan.Add(DECL_PART(CreateFinalizeBuildIndexMainTable), finalize);
        return plan;
    }

    const auto index = table.Child(config.GetIndexName());
    if (auto refusal = CheckBuiltIndex(index)) {
        return *refusal;
    }
    index->PathId.ToProto(finalize.MutableFinalizeBuildIndexMainTable()->MutableOutcome()->MutableApply()->MutableIndexPathId());
    plan.Add(DECL_PART(CreateFinalizeBuildIndexMainTable), finalize);

    auto ready = Part(c, table, NKikimrSchemeOp::ESchemeOpAlterTableIndex);
    auto& alter = *ready.MutableAlterTableIndex();
    alter.SetName(index.LeafName());
    alter.SetState(NKikimrSchemeOp::EIndexStateReady);
    if (isVector) {
        const auto& description = config.GetVectorIndexKmeansTreeDescription();
        if (c.SS.Indexes.at(index->PathId)->Type == NKikimrSchemeOp::EIndexTypeGlobalHnsw) {
            *alter.MutableHnswIndexDescription()->MutableSettings() = description.GetSettings();
        } else {
            *alter.MutableVectorIndexKmeansTreeDescription() = description;
        }
    }
    plan.Add(DECL_PART(CreateAlterTableIndex), ready);
    if (config.GetForReplication()) {
        return plan; // no shadow and no snapshot in the tables of the index
    }

    const TDropRules rules{.Internal = c.Tx.GetInternal(), .Guard = &c.Tx.GetLockGuard()};
    for (const auto& [name, implId] : index->GetChildren()) {
        const auto impl = index.Child(name);
        if (impl.IsDeleted()) {
            continue;
        }
        if (IsBuildImplTable(name)) {
            if (auto refusal = PlanDrop(plan, impl, rules)) {
                return *refusal;
            }
            continue;
        }

        const auto checks = impl.Check();
        checks
            .IsTable()
            .IsInsideTableIndexPath()
            .NotUnderDeleting()
            .NotUnderOperation();
        if (!checks) {
            return TRefusal::From(checks);
        }
        if (c.SS.HasTableSnapshot(implId)) { // a unique index after its validation
            auto tx = Part(c, index, NKikimrSchemeOp::ESchemeOpFinalizeBuildIndexMainTable);
            auto& op = *tx.MutableFinalizeBuildIndexMainTable();
            op.SetTableName(name);
            op.SetSnapshotTxId(ui64(c.SS.GetSingleTableSnapshot(implId)));
            op.SetBuildIndexId(config.GetBuildIndexId());
            plan.Add(DECL_PART(CreateFinalizeBuildIndexMainTable), tx);
        } else {
            auto tx = TransactionTemplate(index.PathString(), NKikimrSchemeOp::ESchemeOpFinalizeBuildIndexImplTable);
            tx.SetInternal(c.Tx.GetInternal());
            if (impl.IsLocked()) {
                *tx.MutableLockGuard() = c.Tx.GetLockGuard();
            }
            auto& op = *tx.MutableAlterTable();
            op.SetName(name);
            auto& policy = *op.MutablePartitionConfig()->MutableCompactionPolicy();
            policy = c.SS.Tables.at(implId)->PartitionConfig().GetCompactionPolicy();
            policy.SetKeepEraseMarkers(false);
            op.MutablePartitionConfig()->SetShadowData(false);
            plan.Add(DECL_PART(CreateFinalizeBuildIndexImplTable), tx);
        }
    }
    return plan;
}

TPlanned PlanCancelBuild(const TPlanContext& c) {
    const auto& config = c.Tx.GetCancelIndexBuild();
    const auto table = c.Resolve(config.GetTablePath());
    if (auto refusal = CheckBuiltTable(c, table, config, "cancellation")) {
        return *refusal;
    }

    TRequestPlan plan;
    const auto* build = c.SS.IndexBuilds.FindPtr(TIndexBuildId(config.GetBuildIndexId()));
    auto finalize = FinalizeTask(c, table, config, build && *build && (*build)->IsBuildVectorIndex());
    if (config.GetIndexName().empty()) { // a build of columns
        plan.Add(DECL_PART(CreateFinalizeBuildIndexMainTable), finalize);
        return plan;
    }

    const auto index = table.Child(config.GetIndexName());
    if (auto refusal = CheckBuiltIndex(index)) {
        return *refusal;
    }
    index->PathId.ToProto(finalize.MutableFinalizeBuildIndexMainTable()->MutableOutcome()->MutableCancel()->MutableIndexPathId());
    plan.Add(DECL_PART(CreateFinalizeBuildIndexMainTable), finalize);
    if (auto refusal = PlanDrop(plan, index, {.Internal = c.Tx.GetInternal(), .Guard = &c.Tx.GetLockGuard()})) {
        return *refusal;
    }
    return plan;
}

} // namespace

DECL_PLANNER(CreateBuildIndex, PlanBuildIndex)
DECL_PLANNER(ApplyBuildIndex, PlanApplyBuild)
DECL_PLANNER(CancelBuildIndex, PlanCancelBuild)

ISubOperation::TPtr CreateBuildColumn(TOperationId id, const TTxTransaction& tx, TOperationContext& context) {
    return BuildParts(PlanBuildColumn({*context.SS, id, tx, context.Ctx, context}), id).front();
}

ISubOperation::TPtr DropBuildColumn(TOperationId id, const TTxTransaction& tx, TOperationContext& context) {
    return BuildParts(PlanDropBuildColumn({*context.SS, id, tx, context.Ctx, context}), id).front();
}

} // namespace NKikimr::NSchemeShard
