#include <ydb/core/tx/schemeshard/declarative/plan.h>
#include <ydb/core/tx/schemeshard/olap/common/common.h>
#include <ydb/core/tx/schemeshard/olap/operations/local_index_helpers.h>
#include <ydb/core/tx/schemeshard/olap/schema/schema.h>

#include <ydb/core/base/appdata.h>

namespace NKikimr::NSchemeShard {

namespace {

using namespace NDecl;
using enum NKikimrScheme::EStatus;

TTxTransaction IndexTask(const TString& table, NKikimrSchemeOp::EOperationType type) {
    auto tx = TransactionTemplate(table, type);
    tx.SetInternal(true);
    return tx;
}

void PlanCreateIndex(TRequestPlan& plan, const TString& table, const NKikimrSchemeOp::TIndexCreationConfig& index) {
    auto tx = IndexTask(table, NKikimrSchemeOp::ESchemeOpCreateTableIndex);
    *tx.MutableCreateTableIndex() = index;
    plan.Add(DECL_PART(CreateNewColumnTableLocalIndex), tx);
}

void PlanDropIndex(TRequestPlan& plan, const TString& table, const TString& name) {
    auto tx = IndexTask(table, NKikimrSchemeOp::ESchemeOpDropTableIndex);
    tx.MutableDrop()->SetName(name);
    plan.Add(DECL_PART(CreateDropColumnTableLocalIndex), tx);
}

bool IsLiveColumnTable(const TPath& path) {
    return path.IsResolved() && !path.IsDeleted() && path->IsColumnTable();
}

TPlanned PlanCreateColumnTable(const TPlanContext& c) {
    const auto& request = c.Tx.GetCreateColumnTable();
    TRequestPlan plan;
    plan.Add(DECL_PART(CreateNewColumnTable), c.Tx);

    if (request.HasSchemaPresetName() || !request.GetSchema().IndexesSize()
        || !AppData()->FeatureFlags.GetEnableLocalIndexAsSchemeObject())
    {
        return plan;
    }

    TSimpleErrorCollector errors;
    TOlapSchema parsed;
    if (!parsed.ParseFromProto(request.GetSchema(), errors, AppData()->ColumnShardConfig.GetAllowNullableColumnsInPK())) {
        const bool invalid = !errors->Ok() && errors->GetStatus() == StatusInvalidParameter;
        return TRefusal{invalid ? StatusInvalidParameter : StatusSchemeError,
            errors->Ok() ? TString("Failed to parse column table schema") : TString(errors->GetErrorMessage())};
    }
    NKikimrSchemeOp::TColumnTableSchema schema;
    parsed.Serialize(schema);

    const auto columns = NOlap::BuildColumnIdToNameMap(schema);
    for (const auto& description : schema.GetIndexes()) {
        NKikimrSchemeOp::TIndexCreationConfig index;
        if (!NOlap::ConvertOlapIndexToCreationConfig(description, columns, index)) {
            return TRefusal{StatusSchemeError, TStringBuilder() << "Failed to convert index '" << description.GetName() << "' to creation config"};
        }
        PlanCreateIndex(plan, c.Tx.GetWorkingDir() + "/" + request.GetName(), index);
    }
    return plan;
}

// One index can take part only in one change.
std::optional<TRefusal> FindConflict(const NKikimrSchemeOp::TAlterColumnTableSchema& alter) {
    THashSet<TString> upserted;
    for (const auto& index : alter.GetUpsertIndexes()) {
        upserted.insert(index.GetName());
    }
    const THashSet<TString> dropped(alter.GetDropIndexes().begin(), alter.GetDropIndexes().end());

    THashSet<std::pair<TString, TString>> moves;
    for (const auto& move : alter.GetMoveIndex()) {
        if (!moves.emplace(move.GetSourceName(), move.GetDestinationName()).second) {
            return TRefusal{StatusSchemeError, TStringBuilder() << "Duplicate move operation: moving index '" << move.GetSourceName()
                << "' to '" << move.GetDestinationName() << "' appears multiple times"};
        }
    }
    for (const auto& name : upserted) {
        if (dropped.contains(name)) {
            return TRefusal{StatusSchemeError, TStringBuilder() << "Index '" << name << "' appears in both UpsertIndexes and DropIndexes"};
        }
    }
    THashSet<TString> sources;
    THashSet<TString> destinations;
    for (const auto& [source, destination] : moves) {
        if (dropped.contains(source)) {
            return TRefusal{StatusSchemeError, TStringBuilder() << "Cannot drop and move index '" << source << "' in the same operation"};
        }
        if (!sources.insert(source).second) {
            return TRefusal{StatusSchemeError, TStringBuilder() << "Index '" << source << "' appears as source in multiple move operations"};
        }
        if (!destinations.insert(destination).second) {
            return TRefusal{StatusSchemeError, TStringBuilder() << "Index '" << destination << "' appears as destination in multiple move operations"};
        }
        if (upserted.contains(destination)) {
            return TRefusal{StatusSchemeError, TStringBuilder() << "Cannot move index '" << source << "' to '" << destination
                << "' because destination conflicts with an upsert operation"};
        }
    }
    return std::nullopt;
}

TPlanned PlanAlterColumnTable(const TPlanContext& c) {
    if (TString error; !c.Raw()->CheckApplyIf(c.Tx, error)) {
        return TRefusal{StatusPreconditionFailed, error};
    }

    TRequestPlan plan;
    plan.Add(DECL_PART(CreateAlterColumnTable), c.Tx);

    const TString name = c.Tx.HasAlterColumnTable() ? c.Tx.GetAlterColumnTable().GetName() : c.Tx.GetAlterTable().GetName();
    const TPath table = c.Resolve(c.Tx.GetWorkingDir()).Dive(name);
    if (!IsLiveColumnTable(table)) {
        return plan; // the part tells what is wrong
    }
    const auto& alter = c.Tx.GetAlterColumnTable().GetAlterSchema();
    if (auto refusal = FindConflict(alter)) {
        return *refusal;
    }
    if (!AppData()->FeatureFlags.GetEnableLocalIndexAsSchemeObject()) {
        return plan;
    }

    const auto exists = [&](const TString& index) {
        const TPath path = table.Child(index);
        return path.IsResolved() && !path.IsDeleted() && path->IsTableIndex();
    };
    const TString tablePath = c.Tx.GetWorkingDir() + "/" + name;

    for (const auto& request : alter.GetUpsertIndexes()) {
        NKikimrSchemeOp::TIndexAlteringConfig index;
        if (!NOlap::ConvertRequestedIndexToAlteringConfig(request, index)) {
            return TRefusal{StatusSchemeError, TStringBuilder() << "Failed to convert index '" << request.GetName() << "' to altering config"};
        }
        if (exists(request.GetName())) {
            auto tx = IndexTask(tablePath, NKikimrSchemeOp::ESchemeOpAlterTableIndex);
            *tx.MutableAlterTableIndex() = index;
            plan.Add(DECL_PART(CreateAlterColumnTableLocalIndex), tx);
        } else {
            NKikimrSchemeOp::TIndexCreationConfig created;
            NOlap::ConvertAlteringConfigToCreationConfig(index, created);
            PlanCreateIndex(plan, tablePath, created);
        }
    }

    for (const auto& index : THashSet<TString>(alter.GetDropIndexes().begin(), alter.GetDropIndexes().end())) {
        if (!exists(index)) {
            return TRefusal{StatusSchemeError, TStringBuilder() << "Cannot drop index '" << index << "' because it does not exist"};
        }
        PlanDropIndex(plan, tablePath, index);
    }

    for (const auto& move : alter.GetMoveIndex()) {
        const auto& source = move.GetSourceName();
        const auto& destination = move.GetDestinationName();
        if (!exists(source)) {
            return TRefusal{StatusSchemeError, TStringBuilder() << "Cannot rename index '" << source << "' because it does not exist"};
        }
        if (exists(destination)) {
            if (!move.GetReplaceDestination()) {
                return TRefusal{StatusSchemeError, TStringBuilder() << "Cannot rename index '" << source << "' to '" << destination
                    << "' because destination index already exists"};
            }
            PlanDropIndex(plan, tablePath, destination);
        }
        auto tx = MoveLocalIndexTask(tablePath, source, destination);
        tx.SetInternal(true);
        plan.Add(DECL_PART(CreateMoveColumnTableLocalIndex), tx);
    }
    return plan;
}

TPlanned PlanDropColumnTable(const TPlanContext& c) {
    TRequestPlan plan;
    plan.Add(DECL_PART(CreateDropColumnTable), c.Tx);

    const auto& drop = c.Tx.GetDrop();
    const TPath table = drop.HasId()
        ? c.Resolve(c.SS.MakeLocalId(drop.GetId()))
        : c.Resolve(c.Tx.GetWorkingDir()).Dive(drop.GetName());
    if (!IsLiveColumnTable(table)) {
        return plan; // the part tells what is wrong
    }
    for (const auto& [name, id] : table.Base()->GetChildren()) {
        const auto* index = c.SS.Indexes.FindPtr(id);
        if (index && TTableIndexInfo::IsLocalIndex((*index)->Type) && !c.SS.PathsById.at(id)->Dropped()) {
            PlanDropIndex(plan, table.PathString(), name);
        }
    }
    return plan;
}

TPlanned PlanMoveLocalIndex(const TPlanContext& c) {
    if (!c.SS.EnableMoveIndex) {
        return TRefusal{StatusPreconditionFailed, "Move index is not supported yet"};
    }
    if (TString error; !c.Raw()->CheckApplyIf(c.Tx, error)) {
        return TRefusal{StatusPreconditionFailed, error};
    }

    const auto& move = c.Tx.GetMoveIndex();
    const TPath table = c.Resolve(move.GetTablePath());
    {
        const auto checks = table.Check();
        checks
            .NotEmpty()
            .NotUnderDomainUpgrade()
            .IsAtLocalSchemeShard()
            .IsResolved()
            .NotDeleted()
            .IsColumnTable()
            .NotUnderDeleting()
            .NotUnderOperation()
            .IsCommonSensePath();
        if (!checks) {
            return TRefusal::From(checks);
        }
    }
    {
        const TPath source = table.Child(move.GetSrcPath());
        const auto checks = source.Check();
        checks
            .NotEmpty()
            .IsResolved()
            .NotDeleted()
            .IsTableIndex()
            .NotUnderDeleting()
            .NotUnderOperation();
        if (!checks) {
            return TRefusal::From(checks);
        }
    }
    if (const TPath destination = table.Child(move.GetDstPath()); destination.IsResolved() && !destination.IsDeleted()) {
        return TRefusal{StatusSchemeError, TStringBuilder() << "Path '" << move.GetDstPath() << "' already exists under '" << move.GetTablePath() << "'"};
    }

    // An empty alter puts the table under this operation.
    auto alter = IndexTask(table.Parent().PathString(), NKikimrSchemeOp::ESchemeOpAlterColumnTable);
    alter.MutableAlterColumnTable()->SetName(table.LeafName());
    alter.MutableAlterColumnTable()->MutableAlterSchema();

    TRequestPlan plan;
    plan.Add(DECL_PART(CreateAlterColumnTable), alter);
    plan.Add(DECL_PART(CreateMoveColumnTableLocalIndex), c.Tx);
    return plan;
}

} // namespace

DECL_PLANNER(CreateColumnTableWithLocalIndexes, PlanCreateColumnTable)
DECL_PLANNER(AlterColumnTableWithLocalIndexes, PlanAlterColumnTable)
DECL_PLANNER(DropColumnTableWithLocalIndexes, PlanDropColumnTable)
DECL_PLANNER(CreateConsistentMoveLocalIndex, PlanMoveLocalIndex)

} // namespace NKikimr::NSchemeShard
