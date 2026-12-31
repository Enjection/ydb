#include <ydb/core/tx/schemeshard/declarative/requests/drop_children.h>

#include <ydb/core/base/table_index.h>

namespace NKikimr::NSchemeShard {

namespace NDecl {

std::optional<TRefusal> PlanDrop(TRequestPlan& plan, const TPath& path, const TDropRules& rules) {
    {
        const auto checks = path.Check();
        checks
            .NotEmpty()
            .IsResolved()
            .NotDeleted()
            .NotUnderDeleting()
            .NotUnderOperation();
        if (!checks) {
            return TRefusal::From(checks);
        }
    }

    const auto add = [&](NKikimrSchemeOp::EOperationType type, auto factory) {
        auto tx = TransactionTemplate(path.Parent().PathString(), type);
        tx.MutableDrop()->SetName(path->Name);
        if (rules.Internal) {
            tx.SetInternal(true);
        }
        if (rules.Guard && path.IsLocked()) {
            *tx.MutableLockGuard() = *rules.Guard;
        }
        plan.Add(factory, tx);
    };
    switch (path->PathType) {
    case NKikimrSchemeOp::EPathTypeTable:
        add(NKikimrSchemeOp::ESchemeOpDropTable, DECL_PART(CreateDropTable));
        break;
    case NKikimrSchemeOp::EPathTypeTableIndex:
        add(NKikimrSchemeOp::ESchemeOpDropTableIndex, DECL_PART(CreateDropTableIndex));
        break;
    case NKikimrSchemeOp::EPathTypeSequence:
        add(NKikimrSchemeOp::ESchemeOpDropSequence, DECL_PART(CreateDropSequence));
        break;
    case NKikimrSchemeOp::EPathTypeCdcStream:
        add(NKikimrSchemeOp::ESchemeOpDropCdcStreamImpl, DECL_PART(CreateDropCdcStreamImpl));
        break;
    case NKikimrSchemeOp::EPathTypePersQueueGroup:
        add(NKikimrSchemeOp::ESchemeOpDropPersQueueGroup, DECL_PART(CreateDropPQ));
        break;
    default:
        return TRefusal{NKikimrScheme::StatusPreconditionFailed, TStringBuilder() << "Cannot drop " << path.PathString()
            << ": unexpected object inside a table"};
    }
    return PlanDropChildren(plan, path, rules);
}

std::optional<TRefusal> PlanDropChildren(TRequestPlan& plan, const TPath& path, const TDropRules& rules) {
    for (const auto& [name, _] : path.Base()->GetChildren()) {
        const auto child = path.Child(name);
        if (child.IsDeleted()) {
            continue;
        }
        if (auto refusal = PlanDrop(plan, child, rules)) {
            return refusal;
        }
    }
    return std::nullopt;
}

} // namespace NDecl

namespace {

using namespace NDecl;

TPlanned PlanDropTable(const TPlanContext& c) {
    const auto& drop = c.Tx.GetDrop();
    const TPath table = drop.HasId()
        ? c.Resolve(c.SS.MakeLocalId(drop.GetId()))
        : c.Resolve(c.Tx.GetWorkingDir()).Dive(drop.GetName());
    {
        const auto checks = table.Check();
        checks
            .NotEmpty()
            .IsResolved()
            .NotDeleted();
        if (checks && table->IsColumnTable()) {
            checks
                .NotUnderDeleting()
                .NotUnderOperation()
                .IsCommonSensePath();
        } else if (checks) {
            checks
                .IsTable()
                .NotUnderDeleting()
                .NotUnderOperation();
            const bool buildTable = table.Parent()->IsTableIndex() && NTableIndex::IsBuildImplTable(table.LeafName());
            if (!buildTable && !c.Tx.GetInternal()) {
                checks.IsCommonSensePath();
            }
        }
        if (!checks) {
            auto refusal = TRefusal::From(checks);
            if (table.IsResolved() && table->IsTable() && (table->PlannedToDrop() || table->Dropped())) {
                refusal.DropTxId = table->DropTxId;
                refusal.PathId = table->PathId;
            }
            return refusal;
        }
    }

    TRequestPlan plan;
    if (table->IsColumnTable()) { // the statement does not tell which kind of table it is
        plan.Append([&c](TVector<ISubOperation::TPtr>& result, TOperationId id) {
            result = DropColumnTableWithLocalIndexes(id, c.Tx, c.Operation);
        });
        return plan;
    }

    if (c.Tx.HasExpectedReplicationOwnerPathId()) {
        const auto& config = c.SS.Tables.at(table->PathId)->ReplicationConfig();
        if (config.HasOwnerPathId()
            && TPathId::FromProto(config.GetOwnerPathId()) != TPathId::FromProto(c.Tx.GetExpectedReplicationOwnerPathId()))
        {
            return TRefusal{NKikimrScheme::StatusSuccess, "Table is owned by another replication; cleanup skipped"};
        }
    } else if (!table.Parent()->IsTableIndex()) {
        for (const auto& [name, childId] : table->GetChildren()) {
            const auto& child = c.SS.PathsById.at(childId);
            if (child->IsCdcStream() && !child->Dropped() && child->AsyncReplication.IsDefined()
                && c.SS.CdcStreams.at(childId)->ResolvedTimestamps)
            {
                return TRefusal{NKikimrScheme::StatusPreconditionFailed, TStringBuilder()
                    << "Cannot drop table '" << table.PathString() << "': changefeed '" << name
                    << "' feeds a GLOBAL replication; drop the replication first, or drop the changefeed"
                    << " only if its replication no longer exists"};
            }
        }
    }

    plan.Add(DECL_PART(CreateDropTable), c.Tx);
    if (auto refusal = PlanDropChildren(plan, table)) {
        return *refusal;
    }
    return plan;
}

} // namespace

DECL_PLANNER(CreateDropIndexedTable, PlanDropTable)

} // namespace NKikimr::NSchemeShard
