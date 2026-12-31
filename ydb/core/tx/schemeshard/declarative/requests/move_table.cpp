#include <ydb/core/tx/schemeshard/declarative/plan.h>
#include <ydb/core/tx/schemeshard/schemeshard_cdc_stream_common.h>

#include <ydb/core/base/appdata.h>

namespace NKikimr::NSchemeShard {

namespace {

using namespace NDecl;

void PlanSequences(TRequestPlan& plan, const TPath& srcTable, const TString& dstTable, const THashSet<TString>& names) {
    for (const auto& name : names) {
        auto tx = TransactionTemplate(dstTable, NKikimrSchemeOp::ESchemeOpMoveSequence);
        tx.SetFailOnExist(true);
        tx.MutableMoveSequence()->SetSrcPath(srcTable.PathString() + "/" + name);
        tx.MutableMoveSequence()->SetDstPath(dstTable + "/" + name);
        plan.Add(DECL_PART(CreateMoveSequence), tx);
    }
}

TPlanned PlanMoveTable(const TPlanContext& c) {
    using enum NKikimrScheme::EStatus;

    if (TString error; !c.Raw()->CheckApplyIf(c.Tx, error)) {
        return TRefusal{StatusPreconditionFailed, error};
    }

    TPath src = c.Resolve(c.Tx.GetMoveTable().GetSrcPath());
    TPath dst = c.Resolve(c.Tx.GetMoveTable().GetDstPath());
    {
        const auto checks = src.Check();
        checks
            .IsResolved()
            .NotDeleted()
            .NotAsyncReplicaTable()
            .NotReadOnlyColumnTable()
            .IsCommonSensePath();
        if (!checks) {
            return TRefusal::From(checks);
        }
    }
    if (!src->IsTable() && !src->IsColumnTable()) {
        return TRefusal{StatusPreconditionFailed, "Cannot move non-tables"};
    }
    const auto& flags = AppData()->FeatureFlags;
    if (src->IsColumnTable() && !flags.GetEnableMoveColumnTable()) {
        return TRefusal{StatusPreconditionFailed, "RENAME is prohibited for column tables"};
    }
    if (TString error = "fail checks"; !c.SS.CheckLocks(src->PathId, c.Tx, error)) {
        return TRefusal{StatusMultipleModifications, error};
    }
    if (dst.IsResolved() && !dst.IsDeleted() && dst->IsColumnTable() && dst.IsUnderDeleting()
        && !flags.GetEnableMoveWithColumnTableReplace()) // KIKIMR-22715
    {
        return TRefusal{StatusPreconditionFailed, "Unsupported: feature flag EnableMoveWithColumnTableReplace is off"};
    }

    TRequestPlan plan;
    plan.Add(DECL_PART(CreateMoveTable), MoveTableTask(src, dst));

    for (const auto& [name, childId] : src.Base()->GetChildren()) {
        TPath srcChild = src.Child(name);
        if (srcChild.IsDeleted() || srcChild.IsSequence()) {
            continue;
        }
        if (srcChild.IsCdcStream() || (srcChild.IsTableIndex() && NCdcStreamAtTable::HasCdcStreamOnImplTables(srcChild))) {
            return TRefusal{StatusPreconditionFailed, "Cannot move table with cdc streams"};
        }

        const auto* index = c.SS.Indexes.FindPtr(childId);
        const bool local = index && TTableIndexInfo::IsLocalIndex((*index)->Type);
        TPath dstIndex = dst.Child(name);
        if (local && src->IsColumnTable()) {
            plan.Add(DECL_PART(CreateMoveColumnTableLocalIndex),
                MoveLocalIndexTask(dst.PathString(), src.PathString() + "/" + name, name));
            continue;
        }
        plan.Add(DECL_PART(CreateMoveTableIndex), MoveTableIndexTask(srcChild, dstIndex));
        if (local) {
            continue;
        }

        for (const auto& [implName, _] : srcChild.Base()->GetChildren()) {
            TPath srcImpl = srcChild.Child(implName);
            if (srcImpl.IsDeleted()) {
                continue;
            }
            TPath dstImpl = dstIndex.Child(implName);
            plan.Add(DECL_PART(CreateMoveTable), MoveTableTask(srcImpl, dstImpl));
            PlanSequences(plan, srcImpl, dstImpl.PathString(), GetLocalSequences(c.Operation, srcImpl));
        }
    }
    PlanSequences(plan, src, dst.PathString(), GetLocalSequences(c.Operation, src));
    return plan;
}

} // namespace

DECL_PLANNER(CreateConsistentMoveTable, PlanMoveTable)

void AddMoveSequences(TOperationId nextId, TVector<ISubOperation::TPtr>& result, const TPath& srcTable,
    const TString& dstPath, const THashSet<TString>& sequences)
{
    TRequestPlan plan;
    PlanSequences(plan, srcTable, dstPath, sequences);
    plan.BuildInto(result, nextId);
}

} // namespace NKikimr::NSchemeShard
