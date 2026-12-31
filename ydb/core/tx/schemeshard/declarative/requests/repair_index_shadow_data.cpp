#include <ydb/core/tx/schemeshard/declarative/ops/table.h>
#include <ydb/core/tx/schemeshard/declarative/plan.h>
#include <ydb/core/tx/schemeshard/index/index_build_info.h>
#include <ydb/core/tx/schemeshard/schemeshard__index_shadow_data_repair.h>

#include <ydb/core/base/table_index.h>

namespace NKikimr::NSchemeShard {

TIndexShadowDataRepairCheck CheckIndexShadowDataRepair(TSchemeShard* ss, TPathId pathId) {
    using enum EIndexShadowDataRepairStatus;

    const auto path = TPath::Init(pathId, ss);
    if (!path.IsResolved() || path.IsDeleted()) {
        return {Done, "Implementation table no longer exists"};
    }
    if (!path->IsTable() || path.LeafName() != NTableIndex::ImplTable) {
        return {Invalid, "Expected an index implementation table"};
    }

    const auto indexPath = path.Parent();
    if (!indexPath.IsResolved() || !indexPath->IsTableIndex()) {
        return {Invalid, "Expected a table index parent"};
    }
    if (const auto* child = indexPath.Base()->FindChild(NTableIndex::ImplTable); !child || *child != pathId) {
        return {Invalid, "Implementation table is no longer the index's current child"};
    }
    const auto* index = ss->Indexes.FindPtr(indexPath->PathId);
    if (!index || (*index)->Type != NKikimrSchemeOp::EIndexTypeGlobalUnique) {
        return {Invalid, "Expected a global unique index"};
    }
    const auto* table = ss->Tables.FindPtr(pathId);
    if (!table) {
        return {Invalid, "Implementation table metadata is missing"};
    }
    if (!(*table)->PartitionConfig().HasShadowData()) {
        return {Done, "ShadowData is already cleared"};
    }

    const auto basePath = indexPath.Parent();
    if (!basePath.IsResolved() || !basePath->IsTable()) {
        return {Invalid, "Expected an indexed table"};
    }
    for (const auto& current : {basePath, indexPath, path}) {
        if (current.Base()->IsMigrated()) {
            return {Done, "Path has migrated to another SchemeShard"};
        }
        const auto checks = current.Check();
        checks
            .NotUnderDomainUpgrade()
            .IsAtLocalSchemeShard()
            .NotDeleted()
            .NotUnderDeleting()
            .NotUnderOperation();
        if (!checks) {
            return {Deferred, checks.GetError()};
        }
        if (ss->LockedPaths.contains(current->PathId)) {
            return {Deferred, "Path is locked"};
        }
        if (const auto* snapshots = ss->TablesWithSnapshots.FindPtr(current->PathId); snapshots && !snapshots->empty()) {
            return {Deferred, "Table has an active snapshot"};
        }
        if (const auto* info = ss->Tables.FindPtr(current->PathId); info
            && ((*info)->AlterData || !(*info)->GetSplitOpsInFlight().empty()))
        {
            return {Deferred, "Table has a pending alteration or split/merge"};
        }
    }
    if ((*index)->AlterData) {
        return {Deferred, "Index has a pending alteration"};
    }
    if ((*index)->State != NKikimrSchemeOp::EIndexStateReady) {
        return {Deferred, "Index is not ready"};
    }
    for (const auto& [_, build] : ss->IndexBuilds) {
        if (build->TablePathId == basePath->PathId && !build->IsFinished()) {
            return {Deferred, "Index build has not finished"};
        }
    }
    return {Ready, {}};
}

namespace {

using namespace NDecl;

TPlanned PlanRepairIndexShadowData(const TPlanContext& c) {
    using enum NKikimrScheme::EStatus;

    const auto& alter = c.Tx.GetAlterTable();
    if (!c.Tx.GetInternal() || !alter.HasPathId() || !NRowTable::HasOnlyFields(alter, {"PathId"})) {
        return TRefusal{StatusInvalidParameter, "ShadowData repair requires an internal request containing only AlterTable.PathId"};
    }

    const auto id = TPathId::FromProto(alter.GetPathId());
    const auto check = CheckIndexShadowDataRepair(c.Raw(), id);
    switch (check.Status) {
        case EIndexShadowDataRepairStatus::Done:
            return TRefusal{StatusAlreadyExists, check.Reason};
        case EIndexShadowDataRepairStatus::Deferred:
            return TRefusal{StatusMultipleModifications, check.Reason};
        case EIndexShadowDataRepairStatus::Invalid:
            return TRefusal{StatusInvalidParameter, check.Reason};
        case EIndexShadowDataRepairStatus::Ready:
            break;
    }

    auto tx = TransactionTemplate(c.Resolve(id).Parent().PathString(), NKikimrSchemeOp::ESchemeOpRepairIndexShadowData);
    tx.SetInternal(true);
    *tx.MutableAlterTable()->MutablePathId() = alter.GetPathId();
    auto& config = *tx.MutableAlterTable()->MutablePartitionConfig();
    config.SetShadowData(false);
    *config.MutableCompactionPolicy() = c.SS.Tables.at(id)->PartitionConfig().GetCompactionPolicy();
    config.MutableCompactionPolicy()->SetKeepEraseMarkers(false);

    TRequestPlan plan;
    plan.Add(DECL_PART(CreateFinalizeBuildIndexImplTable), tx);
    return plan;
}

} // namespace

ISubOperation::TPtr CreateRepairIndexShadowData(TOperationId id, const TTxTransaction& tx, TOperationContext& context) {
    return BuildParts(PlanRepairIndexShadowData({*context.SS, id, tx, context.Ctx, context}), id).front();
}

} // namespace NKikimr::NSchemeShard
