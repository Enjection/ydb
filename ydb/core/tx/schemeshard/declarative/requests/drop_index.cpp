#include <ydb/core/tx/schemeshard/declarative/requests/drop_children.h>

#include <ydb/core/base/table_index.h>

namespace NKikimr::NSchemeShard {

namespace {

using namespace NDecl;

bool IsRowIdIndex(const TTableIndexInfo& index) {
    return index.Type == NKikimrSchemeOp::EIndexTypeGlobalUnique
        && index.IndexKeys.size() == 1
        && index.IndexKeys.front() == NTableIndex::NFulltext::RowIdColumn;
}

// A fulltext index can use row ids as document ids. It then needs one ready unique index over them.
std::optional<TRefusal> CheckNotNeeded(const TPlanContext& c, const TPath& table, const TPath& index) {
    if (!IsRowIdIndex(*c.SS.Indexes.at(index->PathId))) {
        return std::nullopt;
    }
    bool needed = false;
    for (const auto& [_, childId] : table->GetChildren()) {
        const auto child = c.SS.PathsById.at(childId);
        const auto* other = c.SS.Indexes.FindPtr(childId);
        if (childId == index->PathId || !other || child->Dropped() || child->PlannedToDrop()) {
            continue;
        }
        if (IsRowIdIndex(**other) && (*other)->State == NKikimrSchemeOp::EIndexStateReady) {
            return std::nullopt;
        }
        const auto* fulltext = std::get_if<NKikimrSchemeOp::TFulltextIndexDescription>(&(*other)->SpecializedIndexDescription);
        needed |= fulltext && fulltext->GetUseRowIdAsDocId();
    }
    if (!needed) {
        return std::nullopt;
    }
    return TRefusal{NKikimrScheme::StatusPreconditionFailed, TStringBuilder()
        << "Cannot drop unique index '" << index.LeafName() << "' over '"
        << NTableIndex::NFulltext::RowIdColumn << "' of table '" << table.PathString()
        << "': it is required by a fulltext index to resolve documents back to the primary key;"
        << " drop the fulltext index(es) first"};
}

TPlanned PlanDropIndex(const TPlanContext& c) {
    const auto& request = c.Tx.GetDropIndex();
    const auto workingDir = c.Resolve(c.Tx.GetWorkingDir());
    const auto table = workingDir.Child(request.GetTableName());
    {
        const auto checks = table.Check();
        checks
            .NotEmpty()
            .NotUnderDomainUpgrade()
            .IsAtLocalSchemeShard()
            .IsResolved()
            .NotDeleted()
            .IsTable()
            .NotUnderDeleting()
            .NotUnderOperation()
            .IsCommonSensePath();
        if (!c.Tx.GetInternal()) {
            checks.NotAsyncReplicaTable();
        }
        if (!checks) {
            return TRefusal::From(checks);
        }
    }
    const auto index = table.Child(request.GetIndexName());
    {
        const auto checks = index.Check();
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
    if (TString error; !c.Raw()->CheckApplyIf(c.Tx, error)) {
        return TRefusal{NKikimrScheme::StatusPreconditionFailed, error};
    }
    if (TString error; !c.SS.CheckLocks(table->PathId, c.Tx, error)) {
        return TRefusal{NKikimrScheme::StatusMultipleModifications, error};
    }
    if (auto refusal = CheckNotNeeded(c, table, index)) {
        return *refusal;
    }

    TRequestPlan plan;
    const auto& info = *c.SS.Indexes.at(index->PathId);
    if (info.Type == NKikimrSchemeOp::EIndexTypeLocalBloomFilter) {
        // The filter itself is a setting of the table.
        auto tx = TransactionTemplate(workingDir.PathString(), NKikimrSchemeOp::ESchemeOpAlterTable);
        tx.SetInternal(c.Tx.GetInternal());
        tx.MutableAlterTable()->SetName(table.LeafName());
        tx.MutableAlterTable()->MutablePartitionConfig()->AddDropByKeyFilterPrefixLengths(info.IndexKeys.size());
        plan.Add(DECL_PART(CreateAlterTable), tx);
    } else {
        auto tx = TransactionTemplate(workingDir.PathString(), NKikimrSchemeOp::ESchemeOpDropTableIndexAtMainTable);
        tx.SetInternal(c.Tx.GetInternal());
        *tx.MutableLockGuard() = c.Tx.GetLockGuard();
        tx.MutableDropIndex()->SetTableName(table.LeafName());
        tx.MutableDropIndex()->SetIndexName(index.LeafName());
        plan.Add(DECL_PART(CreateDropTableIndexAtMainTable), tx);
    }
    if (auto refusal = PlanDrop(plan, index)) {
        return *refusal;
    }
    return plan;
}

} // namespace

DECL_PLANNER(CreateDropIndex, PlanDropIndex)

// For planners of other requests. The refusal is also in the list: it cannot be overlooked.
ISubOperation::TPtr AddDropIndex(TVector<ISubOperation::TPtr>& result, const TOperationId& nextId, const TPath& index) {
    TRequestPlan plan;
    if (auto refusal = PlanDrop(plan, index)) {
        result.push_back(CreateReject(NextPartId(nextId, result), refusal->Status, refusal->Reason));
        return result.back();
    }
    plan.BuildInto(result, nextId);
    return nullptr;
}

} // namespace NKikimr::NSchemeShard
