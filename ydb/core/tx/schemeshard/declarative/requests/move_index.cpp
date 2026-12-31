#include <ydb/core/tx/schemeshard/declarative/plan.h>
#include <ydb/core/tx/schemeshard/schemeshard_cdc_stream_common.h>

namespace NKikimr::NSchemeShard {

namespace {

using namespace NDecl;

TPlanned PlanMoveIndex(const TPlanContext& c) {
    using enum NKikimrScheme::EStatus;

    if (!c.SS.EnableMoveIndex && !c.Tx.GetInternal()) {
        return TRefusal{StatusPreconditionFailed, "Move index is not supported yet"};
    }
    if (TString error; !c.Raw()->CheckApplyIf(c.Tx, error)) {
        return TRefusal{StatusPreconditionFailed, error};
    }

    const auto& request = c.Tx.GetMoveIndex();
    TPath table = c.Resolve(request.GetTablePath());
    {
        const auto checks = table.Check();
        checks
            .NotEmpty()
            .NotUnderDomainUpgrade()
            .IsAtLocalSchemeShard()
            .IsResolved()
            .NotDeleted()
            .IsTable()
            .NotAsyncReplicaTable()
            .NotUnderDeleting()
            .NotUnderOperation()
            .IsCommonSensePath();
        if (!checks) {
            return TRefusal::From(checks);
        }
    }
    if (TString error = "fail checks"; !c.SS.CheckLocks(table->PathId, c.Tx, error)) {
        return TRefusal{StatusMultipleModifications, error};
    }

    TPath src = table.Child(request.GetSrcPath());
    {
        const auto checks = src.Check();
        checks
            .NotEmpty()
            .NotUnderDomainUpgrade()
            .IsAtLocalSchemeShard()
            .IsResolved()
            .NotDeleted()
            .IsTableIndex()
            .NotUnderDeleting()
            .NotUnderOperation();
        if (!checks) {
            return TRefusal::From(checks);
        }
    }
    if (NCdcStreamAtTable::HasCdcStreamOnImplTables(src)) {
        return TRefusal{StatusPreconditionFailed, "Cannot move index with cdc streams"};
    }

    TRequestPlan plan;
    auto update = TransactionTemplate(table.Parent().PathString(), NKikimrSchemeOp::ESchemeOpAlterTable);
    *update.MutableLockGuard() = c.Tx.GetLockGuard();
    update.MutableAlterTable()->SetName(table.LeafName());
    plan.Add(DECL_PART(CreateUpdateMainTableOnIndexMove), update);

    if (request.GetDstPath().empty() || request.GetDstPath().Contains('/')) {
        return TRefusal{StatusSchemeError, TStringBuilder() << "Invalid index name '" << request.GetDstPath() << "'"};
    }
    TPath dst = table.Child(request.GetDstPath());
    {
        const auto checks = dst.Check();
        checks
            .NotEmpty()
            .NotUnderDomainUpgrade()
            .IsAtLocalSchemeShard()
            .IsResolved()
            .NotDeleted()
            .NotUnderOperation()
            .IsTableIndex();
        if (checks) {
            if (!request.GetAllowOverwrite()) {
                return TRefusal{StatusSchemeError, TStringBuilder()
                    << "Index " << request.GetDstPath() << "exists, but overwrite flag has not been set"};
            }
            if (NCdcStreamAtTable::HasCdcStreamOnImplTables(dst)) {
                return TRefusal{StatusPreconditionFailed, "Cannot replace index with cdc streams"};
            }
            plan.Append([dst](TVector<ISubOperation::TPtr>& result, TOperationId id) { AddDropIndex(result, id, dst); });
        }
    }

    plan.Add(DECL_PART(CreateMoveTableIndex), MoveTableIndexTask(src, dst));
    for (const auto& [name, _] : src->GetChildren()) {
        TPath srcImpl = src.Child(name);
        if (srcImpl.IsDeleted()) {
            continue;
        }
        TPath dstImpl = dst.Child(name);
        plan.Add(DECL_PART(CreateMoveTable), MoveTableTask(srcImpl, dstImpl));
        plan.Append([srcImpl, dstPath = dstImpl.PathString(), names = GetLocalSequences(c.Operation, srcImpl)]
            (TVector<ISubOperation::TPtr>& result, TOperationId id) { AddMoveSequences(id, result, srcImpl, dstPath, names); });
    }
    return plan;
}

} // namespace

DECL_PLANNER(CreateConsistentMoveIndex, PlanMoveIndex)

} // namespace NKikimr::NSchemeShard
