#include <ydb/core/tx/schemeshard/declarative/declared.h>
#include <ydb/core/tx/schemeshard/declarative/ops/external.h>

#include <ydb/core/scheme/scheme_types_proto.h>

#include <yql/essentials/minikql/mkql_type_ops.h>

namespace NKikimr::NSchemeShard {

namespace {

using namespace NDecl;
using TDescription = NKikimrSchemeOp::TExternalTableDescription;

TRefusal BadTable(const TString& reason) {
    return {NKikimrScheme::StatusSchemeError, reason};
}

enum class ESourceUse { Change, Read };

TChecked<TPathId> CheckDataSource(const TCheckContext& c, const TString& path, ESourceUse use) {
    const auto source = c.Resolve(path);
    const auto checks = source.Check();
    checks
        .NotUnderDomainUpgrade()
        .IsAtLocalSchemeShard()
        .IsResolved()
        .NotDeleted()
        .NotUnderDeleting()
        .IsCommonSensePath()
        .IsExternalDataSource();
    if (use == ESourceUse::Change) {
        checks.NotUnderOperation();
    }
    if (!checks) {
        return TRefusal::From(checks);
    }
    return source->PathId;
}

TString FindError(const TString& sourceType, const TDescription& desc) {
    if (sourceType != "ObjectStorage") {
        return "Only ObjectStorage source type supported but got " + sourceType;
    }
    if (!desc.GetLocation()) {
        return "Location must not be empty";
    }
    if (auto error = TooLong("length of location", desc.GetLocation().size(), MaxExternalFieldSize)) {
        return error;
    }
    if (auto error = TooLong("size of content", desc.GetContent().size(), MaxExternalContentSize)) {
        return error;
    }
    if (!desc.GetDataSourcePath()) {
        return "Data source path must not be empty";
    }
    if (!desc.ColumnsSize()) {
        return "The schema must have at least one column";
    }
    if (desc.GetSourceType() != "General") {
        return "Only general data source has been supported as request";
    }
    return {};
}

TString ParseColumns(const TDescription& desc, TExternalTableInfo& table, NKikimrExternalSources::TSchema& schema) {
    ui32 nextId = 1;
    for (const auto& col : desc.GetColumns()) {
        const auto& name = col.GetName();
        if (!name) {
            return "Columns cannot have an empty name";
        }
        if (col.HasTypeId()) {
            return TStringBuilder() << "Cannot set TypeId for column '" << name << "', use Type";
        }
        if (!col.HasType()) {
            return TStringBuilder() << "Missing Type for column '" << name << "'";
        }

        const auto typeName = NMiniKQL::AdaptLegacyYqlType(col.GetType());
        NScheme::TTypeInfo type;
        if (TString error; !GetTypeInfo(AppData()->TypeRegistry->GetType(typeName), col.GetTypeInfo(), typeName, name, type, error)) {
            return error;
        }
        const auto typeMod = type.GetPgTypeMod(typeName);
        if (AppData()->FeatureFlags.GetDisablePgCompatibility() && type.GetTypeId() == NScheme::NTypeIds::Pg) {
            return TStringBuilder() << "PostgreSQL compatibility is disabled for column '" << name << "' of type '"
                << NScheme::TypeName(type, typeMod) << "' (DisablePgCompatibility feature flag is on)";
        }

        const ui32 id = col.HasId() ? col.GetId() : nextId;
        if (!table.Columns.emplace(id, TTableInfo::TColumn(name, id, type, typeMod, col.GetNotNull())).second) {
            return TStringBuilder() << "Duplicate column id: " << id;
        }
        nextId = std::max(nextId, id + 1);

        auto& column = *schema.add_column();
        column.set_name(name);
        NScheme::ProtoFromTypeInfo(type, *column.mutable_type(), col.GetNotNull());
    }
    return {};
}

struct TParsedTable {
    TPathId SourceId;
    TExternalTableInfo::TPtr Table;
    TPathId OldSourceId; // only if a replace changes the source
};

TChecked<TParsedTable> ParseTable(const TCheckContext& c, ui64 version) {
    const auto& desc = c.Tx.GetCreateExternalTable();
    const auto checked = CheckDataSource(c, desc.GetDataSourcePath(), ESourceUse::Change);
    if (const auto* refusal = std::get_if<TRefusal>(&checked)) {
        return *refusal;
    }
    const auto sourceId = std::get<TPathId>(checked);
    const auto& sourceType = c.SS.ExternalDataSources.at(sourceId)->SourceType;
    if (const auto error = FindError(sourceType, desc)) {
        return BadTable(error);
    }

    TExternalTableInfo::TPtr table = new TExternalTableInfo();
    table->SourceType = sourceType;
    table->DataSourcePath = desc.GetDataSourcePath();
    table->Location = desc.GetLocation();
    table->AlterVersion = version;

    NKikimrExternalSources::TSchema schema;
    if (const auto error = ParseColumns(desc, *table, schema)) {
        return BadTable(error);
    }
    try {
        NKikimrExternalSources::TGeneral general;
        general.ParseFromStringOrThrow(desc.GetContent());
        const auto type = NYql::DatabaseTypeFromString(sourceType);
        if (!type) {
            return BadTable("Unknown source type: " + sourceType);
        }
        const auto source = c.SS.ExternalSourceFactory->GetOrCreate(*type);
        if (!source->HasExternalTable()) {
            return BadTable("External table isn't supported for " + sourceType);
        }
        table->Content = source->Pack(schema, general);
    } catch (...) {
        return BadTable(CurrentExceptionMessage());
    }
    return TParsedTable{.SourceId = sourceId, .Table = table};
}

// The data source knows its tables: it cannot be dropped before them.
void AddReference(TChanges& changes, const TPathId& sourceId, const TPath& table) {
    auto& reference = *changes.Edit<TExternalDataSourceInfo>(sourceId).ExternalTableReferences.AddReferences();
    reference.SetPath(table.PathString());
    table->PathId.ToProto(reference.MutablePathId());
}

void RemoveReference(TChanges& changes, const TPathId& sourceId, const TPathId& tableId) {
    auto& references = *changes.Edit<TExternalDataSourceInfo>(sourceId).ExternalTableReferences.MutableReferences();
    EraseIf(references, [&](const auto& reference) { return TPathId::FromProto(reference.GetPathId()) == tableId; });
}

struct TCreateExternalTable {
    static constexpr TPartDesc Desc{
        .Name = "TCreateExternalTable",
        .Type = TTxState::TxCreateExternalTable,
        .Kind = EKind::Create,
        .Target = NKikimrSchemeOp::EPathTypeExternalTable,
    };
    using TObject = TExternalTableInfo;
    using TSteps = TChain<NStep::TPlan<>, NStep::TDone>;

    static TString Name(const TTxTransaction& tx) {
        return tx.GetCreateExternalTable().GetName();
    }

    static constexpr auto CheckRequest = CheckExternalAllowed;

    // The common rule, but a temporary directory is allowed.
    static void ParentRule(const TCheckContext&, const TPath::TChecker& checks) {
        CheckDirectory(checks);
    }

    static TChecked<TParsedTable> Check(const TCheckContext& c) {
        return ParseTable(c, 1);
    }

    static TPathId SourcePath(const TCheckContext&, const TParsedTable& parsed) {
        return parsed.SourceId;
    }

    static void Apply(TApplyContext& c, TParsedTable& parsed) {
        c.Changes.Create(c.PathId(), parsed.Table);
        AddReference(c.Changes, parsed.SourceId, c.Target);
    }

    static void OnPlan(TStepContext& c) {
        c.Changes.Publish(c.TxState.SourcePathId);
    }
};

struct TAlterExternalTable {
    static constexpr TPartDesc Desc{
        .Name = "TAlterExternalTable",
        .Type = TTxState::TxAlterExternalTable,
        .Kind = EKind::Alter,
        .Target = NKikimrSchemeOp::EPathTypeExternalTable,
    };
    using TObject = TExternalTableInfo;
    using TSteps = TChain<NStep::TPlan<>, NStep::TDone>;

    static constexpr auto Name = TCreateExternalTable::Name;
    static constexpr auto CheckRequest = CheckExternalAllowed;
    static constexpr auto ParentRule = TCreateExternalTable::ParentRule;
    static constexpr auto SourcePath = TCreateExternalTable::SourcePath;

    static TChecked<TParsedTable> Check(const TCheckContext& c) {
        const auto& old = *c.SS.ExternalTables.at(c.Target->PathId);
        auto checked = ParseTable(c, old.AlterVersion + 1);
        if (std::holds_alternative<TRefusal>(checked)) {
            return checked;
        }
        auto& parsed = std::get<TParsedTable>(checked);

        const auto oldSource = CheckDataSource(c, old.DataSourcePath, ESourceUse::Change);
        if (const auto* refusal = std::get_if<TRefusal>(&oldSource)) {
            return *refusal;
        }
        if (const auto id = std::get<TPathId>(oldSource); id != parsed.SourceId) {
            parsed.OldSourceId = id;
        }

        for (const auto& [id, column] : old.Columns) { // removed columns stay, like in a table
            if (const auto [it, removed] = parsed.Table->Columns.emplace(id, column); removed) {
                it->second.DeleteVersion = parsed.Table->AlterVersion;
            }
        }
        return checked;
    }

    static void Apply(TApplyContext& c, TParsedTable& parsed) {
        c.Changes.Replace(c.PathId(), parsed.Table);
        PublishReplaced(c);
        if (parsed.OldSourceId) {
            AddReference(c.Changes, parsed.SourceId, c.Target);
            RemoveReference(c.Changes, parsed.OldSourceId, c.PathId());
            c.Changes.Publish(parsed.OldSourceId); // it can be dropped before the plan step
        }
    }

    static void OnPlan(TStepContext& c) {
        c.Changes.ChildrenChanged(c.ParentPathId());
        c.Changes.Publish(c.TxState.SourcePathId);
    }
};

struct TDropExternalTable {
    static constexpr TPartDesc Desc{
        .Name = "TDropExternalTable",
        .Type = TTxState::TxDropExternalTable,
        .Kind = EKind::Drop,
        .Target = NKikimrSchemeOp::EPathTypeExternalTable,
    };
    using TObject = TExternalTableInfo;
    using TSteps = TChain<NStep::TPlan<>, NStep::TDone>;

    static TChecked<TPathId> Check(const TCheckContext& c) {
        return CheckDataSource(c, c.SS.ExternalTables.at(c.Target->PathId)->DataSourcePath, ESourceUse::Read);
    }

    static TPathId SourcePath(const TCheckContext&, const TPathId& sourceId) {
        return sourceId;
    }

    static void Apply(TApplyContext&, TPathId&) {
    }

    static void OnPlan(TStepContext& c) {
        RemoveReference(c.Changes, c.TxState.SourcePathId, c.PathId());
        c.Changes.Publish(c.TxState.SourcePathId);
    }
};

} // namespace

DECL_REQUEST_NAME(ESchemeOpCreateExternalTable, CreateExternalTable)
DECL_PART_FACTORY(CreateNewExternalTable, TCreateExternalTable)
DECL_PART_FACTORY(CreateAlterExternalTable, TAlterExternalTable)
DECL_PART_FACTORY(CreateDropExternalTable, TDropExternalTable)

namespace {

TPlanned PlanCreateExternalTable(const TPlanContext& c) {
    return PlanExternal(c, c.Tx.GetCreateExternalTable().GetName(), {
        .Request = "TCreateExternalTable",
        .Create = CreateNewExternalTable,
        .Alter = CreateAlterExternalTable,
        .AllowInTempDir = true,
    });
}

} // namespace

DECL_PLANNER(CreateNewExternalTable, PlanCreateExternalTable)

} // namespace NKikimr::NSchemeShard
