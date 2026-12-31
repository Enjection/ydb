#include <ydb/core/tx/schemeshard/declarative/ops/table.h>
#include <ydb/core/tx/schemeshard/declarative/plan.h>

#include <ydb/core/base/auth.h>
#include <ydb/core/protos/generated_column.pb.h>

namespace NKikimr::NSchemeShard {

namespace {

using namespace NDecl;
using enum NKikimrScheme::EStatus;

using TSchema = NKikimrSchemeOp::TTableDescription;

// The table itself.

// A sequence that a dropped column takes its values from goes with it, if it lives inside the table.
void DropOwnedSequences(TRequestPlan& plan, const TPlanContext& c, const TPath& table) {
    const auto* info = c.SS.Tables.FindPtr(table->PathId);
    if (!info) { // a dropped table, or the target of a running rename: the alter part refuses
        return;
    }
    const auto& columns = (*info)->Columns;
    for (const auto& dropped : c.Tx.GetAlterTable().GetDropColumns()) {
        const auto found = FindIf(columns, [&](const auto& item) {
            return item.second.Name == dropped.GetName() && !item.second.IsDropped();
        });
        if (found == columns.end() || found->second.DefaultKind != ETableColumnDefaultKind::FromSequence) {
            continue;
        }
        const TString& name = found->second.DefaultValue; // a full path, or a name inside the table
        const auto sequence = table.Child(TString(TStringBuf(name).RNextTok('/')));
        if (!sequence.IsResolved() || sequence.IsDeleted() || !sequence.IsSequence()
            || (name.Contains('/') && name != sequence.PathString()))
        {
            continue;
        }
        auto tx = TransactionTemplate(table.PathString(), NKikimrSchemeOp::ESchemeOpDropSequence);
        tx.MutableDrop()->SetName(sequence.LeafName());
        plan.Add(DECL_PART(CreateDropSequence), tx);
    }
}

// Local bloom filters are indexes in the scheme and prefixes in the partition config.

TVector<TPath> BloomIndexes(const TPlanContext& c, const TPath& table) {
    auto result = NRowTable::LiveIndexes(table);
    EraseIf(result, [&](const auto& path) {
        const auto* index = c.SS.Indexes.FindPtr(path->PathId);
        return !index || (*index)->Type != NKikimrSchemeOp::EIndexTypeLocalBloomFilter;
    });
    return result;
}

std::optional<TRefusal> CheckNewBloomIndexes(const TPlanContext& c, const TPath& table) {
    const auto& alter = c.Tx.GetAlterTable();
    for (const auto& index : alter.GetTableIndexes()) {
        if (index.GetType() != NKikimrSchemeOp::EIndexTypeLocalBloomFilter) {
            return TRefusal{StatusInvalidParameter,
                "Only local bloom filter indexes can be added via alter on table " + alter.GetName()};
        }
        const TVector<TString> keys(index.GetKeyColumnNames().begin(), index.GetKeyColumnNames().end());
        if (AnyOf(BloomIndexes(c, table), [&](const auto& path) { return c.SS.Indexes.at(path->PathId)->IndexKeys == keys; })) {
            return TRefusal{StatusSchemeError,
                "Local bloom filter index over the same columns already exists on table " + alter.GetName()};
        }
    }
    return std::nullopt;
}

void CreateBloomIndexes(TRequestPlan& plan, const TPlanContext& c, const TPath& table) {
    for (const auto& index : c.Tx.GetAlterTable().GetTableIndexes()) {
        auto tx = TransactionTemplate(table.PathString(), NKikimrSchemeOp::ESchemeOpCreateTableIndex);
        tx.SetFailOnExist(c.Tx.GetFailOnExist());
        tx.SetInternal(true); // the table is under alter in the same request
        auto& create = *tx.MutableCreateTableIndex();
        create.SetName(index.GetName());
        create.SetType(index.GetType());
        create.SetState(index.GetState());
        *create.MutableKeyColumnNames() = index.GetKeyColumnNames();
        if (index.HasBloomFilterDescription()) {
            *create.MutableBloomFilterDescription() = index.GetBloomFilterDescription();
        }
        plan.Add(DECL_PART(CreateNewTableIndex), tx);
    }
}

// Changes that the tables of the indexes have to repeat. One part per table.

using TIndexTables = TMap<TPathId, TSchema>;

std::optional<TRefusal> RepeatDropNotNull(TIndexTables& tables, const TPlanContext& c, const TPath& table) {
    const auto& request = c.Tx.GetAlterTable();
    if (!AnyOf(request.GetColumns(), NRowTable::DropsNotNull)) {
        return std::nullopt;
    }
    for (const auto& index : NRowTable::LiveIndexes(table)) {
        if (auto refusal = NRowTable::CheckIndexNotNull(c.SS, index, request)) {
            return refusal;
        }
        for (const auto& [_, id] : index.Base()->GetChildren()) {
            const auto path = c.Resolve(id);
            if (!path.IsResolved() || path.IsDeleted() || !path->IsTable()) {
                continue;
            }
            const auto* info = c.SS.Tables.FindPtr(id);
            if (!info) {
                return TRefusal{StatusPreconditionFailed, "Table metadata is missing for path: " + path.PathString()};
            }
            for (const auto& column : request.GetColumns()) {
                if (NRowTable::DropsNotNull(column) && (*info)->GetColumnIdByNameSlow(column.GetName()) != TTableInfo::InvalidColumnId) {
                    auto& copy = *tables[id].AddColumns();
                    copy.SetName(column.GetName());
                    copy.SetNotNull(false);
                }
            }
        }
    }
    return std::nullopt;
}

void RepeatDetailedMetrics(TIndexTables& tables, const TPlanContext& c, const TPath& table) {
    const auto& request = c.Tx.GetAlterTable();
    if (!request.HasDetailedMetricsSettings() || !AppData()->FeatureFlags.GetEnableDataShardDetailedMetrics()) {
        return;
    }
    for (const auto& index : NRowTable::LiveIndexes(table)) {
        if (!c.SS.IsLocalId(index->PathId)) {
            continue; // a migrated index cannot be altered here and keeps its level
        }
        for (const auto& [_, id] : index.Base()->GetChildren()) {
            const auto& path = *c.SS.PathsById.at(id);
            if (!path.Dropped() && path.IsTable()) {
                *tables[id].MutableDetailedMetricsSettings() = request.GetDetailedMetricsSettings();
            }
        }
    }
}

std::optional<TRefusal> CheckCanAlter(const TPlanContext& c, const TPath& path) {
    const auto checks = path.Check();
    checks
        .NotUnderDomainUpgrade()
        .IsAtLocalSchemeShard()
        .NotUnderDeleting()
        .NotUnderOperation();
    if (!checks) {
        return TRefusal::From(checks);
    }
    if (path->IsTableIndex() && !c.SS.IsLocalId(path->PathId)) {
        return TRefusal{StatusPreconditionFailed, "Cannot alter migrated index"};
    }
    if (path->IsTable() && path.IsLocked()) {
        return TRefusal{StatusMultipleModifications, TStringBuilder()
            << "path is locked by tx " << path.LockedBy() << " (" << path.PathString() << ")"};
    }
    const auto check = [&](const auto* info) -> std::optional<TRefusal> {
        if (!info) {
            return TRefusal{StatusPreconditionFailed, "Path metadata is missing: " + path.PathString()};
        }
        if ((*info)->AlterData) { // some operations do not mark the path
            return TRefusal{StatusMultipleModifications, "path has another alter in flight (" + path.PathString() + ")"};
        }
        return std::nullopt;
    };
    return path->IsTableIndex() ? check(c.SS.Indexes.FindPtr(path->PathId)) : check(c.SS.Tables.FindPtr(path->PathId));
}

// The index is published again with the new versions of its tables.
TTxTransaction TouchIndex(const TPath& index, NKikimrSchemeOp::EIndexState state) {
    auto tx = TransactionTemplate(index.Parent().PathString(), NKikimrSchemeOp::ESchemeOpAlterTableIndex);
    tx.MutableAlterTableIndex()->SetName(index.LeafName());
    tx.MutableAlterTableIndex()->SetState(state);
    return tx;
}

std::optional<TRefusal> AlterIndexTables(TRequestPlan& plan, const TPlanContext& c, const TPath& table) {
    TIndexTables tables;
    if (auto refusal = RepeatDropNotNull(tables, c, table)) {
        return refusal;
    }
    RepeatDetailedMetrics(tables, c, table);

    TSet<TPathId> touched;
    for (auto& [id, alter] : tables) {
        const auto path = c.Resolve(id);
        const auto index = path.Parent();
        if (touched.insert(index->PathId).second) {
            if (auto refusal = CheckCanAlter(c, index)) {
                return refusal;
            }
            auto tx = TouchIndex(index, c.SS.Indexes.at(index->PathId)->State);
            tx.SetInternal(true);
            *tx.MutableLockGuard() = c.Tx.GetLockGuard(); // it looks at the locks of the table
            plan.Add(DECL_PART(CreateAlterTableIndex), tx);
        }
        if (auto refusal = CheckCanAlter(c, path)) {
            return refusal;
        }
        auto tx = TransactionTemplate(index.PathString(), NKikimrSchemeOp::ESchemeOpAlterTable);
        tx.SetInternal(true);
        alter.SetName(path.LeafName());
        *tx.MutableAlterTable() = std::move(alter);
        plan.Add(DECL_PART(CreateAlterTable), tx);
    }
    return std::nullopt;
}

TPlanned PlanTable(const TPlanContext& c, const TPath& table) {
    const auto& alter = c.Tx.GetAlterTable();
    const auto& config = alter.GetPartitionConfig();
    const auto disabledBlooms = config.HasEnableFilterByKey() && !config.GetEnableFilterByKey()
        ? BloomIndexes(c, table) : TVector<TPath>();
    const bool addsIndexes = disabledBlooms.empty() && alter.TableIndexesSize();
    if (addsIndexes) {
        if (auto refusal = CheckNewBloomIndexes(c, table)) {
            return *refusal;
        }
    }

    TRequestPlan plan;
    auto own = c.Tx;
    own.MutableAlterTable()->ClearTableIndexes();
    if (!addsIndexes || !NRowTable::HasOnlyFields(own.GetAlterTable(), {"Name", "PathId"})) {
        plan.Add(DECL_PART(CreateAlterTable), own);
    }
    DropOwnedSequences(plan, c, table);
    for (const auto& index : disabledBlooms) {
        plan.Append([index](auto& result, TOperationId id) { AddDropIndex(result, id, index); });
    }
    if (addsIndexes) {
        CreateBloomIndexes(plan, c, table);
    }
    if (auto refusal = AlterIndexTables(plan, c, table)) {
        return *refusal;
    }
    return plan;
}

// A table of an index.

// Users can change only what does not touch the layout. An internal request may also tune the compaction.
// A cluster administrator can do everything, but only if the list of administrators is not empty.
bool MayAlterIndexTable(const TPlanContext& c) {
    if (IsAdministrator(AppData(), c.Operation.UserToken.Get()) && !AppData()->AdministrationAllowedSIDs.empty()) {
        return true;
    }
    THashSet<TString> allowed = {"PartitioningPolicy", "FollowerCount", "FollowerGroups", "ColumnFamilies"};
    if (c.Tx.GetInternal()) {
        allowed.insert("CompactionPolicy");
    }
    const auto& alter = c.Tx.GetAlterTable();
    const auto& config = alter.GetPartitionConfig();
    return NRowTable::HasOnlyFields(alter, {"Name", "PathId", "PartitionConfig", "ReplicationConfig", "IncrementalBackupConfig"})
        && NRowTable::HasOnlyFields(config, allowed)
        && AllOf(config.GetColumnFamilies(), [](const auto& family) {
            return (!family.HasId() && !family.HasName())
                || (family.HasId() && family.GetId() == 0)
                || (family.HasName() && family.GetName() == "default");
        });
}

TPlanned PlanIndexTable(const TPlanContext& c, const TPath& table, TRequestPlan single) {
    if (table.IsBackupTable() || !table.Parent().IsTableIndex() || !MayAlterIndexTable(c)) {
        return single;
    }
    const auto index = table.Parent();
    if (!c.SS.IsLocalId(index->PathId)) {
        return TRefusal{StatusPreconditionFailed, "Cannot alter migrated index"};
    }

    // An internal request may alter all tables of one index: the first alter makes a version for all.
    const bool shared = c.Tx.GetInternal() && index->LastTxId == c.Id.GetTxId();
    for (const auto& path : {index, table}) {
        const auto checks = path.Check();
        checks
            .NotUnderDomainUpgrade()
            .IsAtLocalSchemeShard()
            .IsResolved()
            .NotDeleted()
            .NotUnderDeleting();
        if (!shared || path->PathId == table->PathId) {
            checks.NotUnderOperation();
        }
        if (!checks) {
            return TRefusal::From(checks);
        }
    }
    if ((!shared && c.SS.Indexes.at(index->PathId)->AlterData) || c.SS.Tables.at(table->PathId)->AlterData) {
        return TRefusal{StatusMultipleModifications, "There's another index table Alter in flight"};
    }
    if (shared) {
        return single;
    }

    auto touch = TouchIndex(index, NKikimrSchemeOp::EIndexStateReady);
    touch.SetInternal(c.Tx.GetInternal());
    TRequestPlan plan;
    plan.Add(DECL_PART(CreateAlterTableIndex), touch);
    plan.Include(single);
    return plan;
}

// The owner may have changed since the sender looked: then there is nothing to clean up.
std::optional<TRefusal> CheckExpectedOwner(const TPlanContext& c, const TPath& path) {
    if (!c.Tx.HasExpectedReplicationOwnerPathId()) {
        return std::nullopt;
    }
    const auto checks = path.Check();
    checks.NotUnderOperation();
    if (!checks) {
        return TRefusal::From(checks);
    }
    const auto* table = c.SS.Tables.FindPtr(path->PathId);
    if (!table) {
        return std::nullopt;
    }
    if ((*table)->AlterData) {
        return TRefusal{StatusMultipleModifications, "There's another Alter in flight"};
    }
    const auto& config = (*table)->ReplicationConfig();
    if (config.HasOwnerPathId()
        && TPathId::FromProto(config.GetOwnerPathId()) != TPathId::FromProto(c.Tx.GetExpectedReplicationOwnerPathId()))
    {
        return TRefusal{StatusSuccess, "Table is owned by another replication; cleanup skipped"};
    }
    return std::nullopt;
}

TPlanned PlanColumnTable(const TPlanContext& c) {
    for (const auto& column : c.Tx.GetAlterTable().GetColumns()) {
        if (column.HasDefaultFromExpression()) {
            return TRefusal{StatusInvalidParameter, column.GetDefaultFromExpression().GetWritable()
                ? "DEFAULT expressions are not supported in column tables"
                : "Generated columns are not supported in column tables"};
        }
    }
    TRequestPlan plan;
    plan.Add(DECL_PART(CreateAlterColumnTable), c.Tx);
    return plan;
}

TPlanned PlanAlterTable(const TPlanContext& c) {
    const auto& alter = c.Tx.GetAlterTable();
    TRequestPlan single;
    single.Add(DECL_PART(CreateAlterTable), c.Tx);

    const auto id = alter.HasPathId() ? TPathId::FromProto(alter.GetPathId()) : InvalidPathId;
    if (!alter.HasName() && !id) {
        return single;
    }
    const auto path = id ? c.Resolve(id) : c.Resolve(c.Tx.GetWorkingDir()).Dive(alter.GetName());
    if (!path.IsResolved()) {
        return single;
    }
    if (alter.ActivateCdcStreamsSize()) {
        if (!path->IsTable()) {
            return TRefusal{StatusPreconditionFailed, "CDC activation requires a row table"};
        }
        return single;
    }
    if (path->IsColumnTable()) {
        return PlanColumnTable(c);
    }
    if (!path->IsTable()) {
        return single;
    }
    if (auto refusal = CheckExpectedOwner(c, path)) {
        return *refusal;
    }
    return path.IsCommonSensePath() || alter.TableIndexesSize() ? PlanTable(c, path) : PlanIndexTable(c, path, single);
}

// The limit is checked for each part alone, and the parts before it are not counted.
std::optional<TRefusal> CheckInFlight(const TSchemeShard& ss, const TVector<ISubOperation::TPtr>& parts) {
    TMap<TTxState::ETxType, ui64> counts;
    for (const auto& part : parts) {
        ++counts[ConvertToTxType(part->GetModifyScheme().GetOperationType())];
    }
    for (const auto& [type, count] : counts) {
        if (TString error; type != TTxState::TxInvalid && !ss.CheckInFlightLimit(type, error, count)) {
            return TRefusal{StatusResourceExhausted, error};
        }
    }
    return std::nullopt;
}

} // namespace

TVector<ISubOperation::TPtr> CreateConsistentAlterTable(TOperationId id, const TTxTransaction& tx, TOperationContext& context) {
    auto parts = BuildParts(PlanAlterTable({*context.SS, id, tx, context.Ctx, context}), id);
    if (parts.size() > 1) {
        if (const auto refusal = CheckInFlight(*context.SS, parts)) {
            return {CreateReject(id, refusal->Status, refusal->Reason)};
        }
    }
    return parts;
}

} // namespace NKikimr::NSchemeShard
