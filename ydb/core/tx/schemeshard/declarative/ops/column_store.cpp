#include "column_common.h"

#include <ydb/core/formats/arrow/accessor/common/const.h>

namespace NKikimr::NSchemeShard {

namespace {

using namespace NDecl;
using enum NKikimrScheme::EStatus;

struct TInitStoreShards {
    static constexpr bool NewShards = true;

    static void Fill(TStepContext& c, NKikimrTxColumnShard::TSchemaTxBody& body) {
        const auto& store = *c.SS.OlapStores.at(c.PathId())->AlterData;
        auto& init = *body.MutableInitShard();
        init.SetDataChannelCount(store.GetStorageConfig().GetDataChannelCount());
        init.SetOwnerPathId(c.PathId().LocalPathId);
        init.SetOwnerPath(c.Target.PathString());
    }
};

struct TCreateStore : TParentIsDirectory {
    static constexpr TPartDesc Desc{
        .Name = "TCreateOlapStore",
        .Type = TTxState::TxCreateOlapStore,
        .Kind = EKind::Create,
        .Target = NKikimrSchemeOp::EPathTypeColumnStore,
    };
    using TObject = TOlapStoreInfo;
    using TSteps = TChain<
        NStep::TCreateShards,
        NStep::TProposeToColumnShards<TInitStoreShards>,
        NStep::TPlan<NStep::EPlan::WithShards>,
        NStep::TWaitColumnShards<>,
        NStep::TDone>;

    struct TNewStore {
        TOlapStoreInfo::TPtr Store;
        TChannelsBindings Channels;
    };

    static TString Name(const TTxTransaction& tx) {
        return tx.GetCreateColumnStore().GetName();
    }

    static std::optional<TRefusal> CheckRequest(const TCheckContext& c) {
        if (!AppData()->FeatureFlags.GetEnableColumnStore()) {
            return TRefusal{StatusPreconditionFailed, "Column stores are not supported"};
        }
        for (const auto& preset : c.Tx.GetCreateColumnStore().GetSchemaPresets()) {
            if (const auto columns = NOlap::CheckColumns(preset.GetSchema().GetColumns(), AppData()); !columns) {
                return TRefusal{StatusSchemeError, columns.error()};
            }
        }
        return std::nullopt;
    }

    static void ParentRule(const TCheckContext& c, const TPath::TChecker& checks) {
        TParentIsDirectory::ParentRule(c, checks);
        checks.NoOlapStore();
    }

    static void CheckTarget(const TCheckContext& c, const TPath::TChecker& checks) {
        const ui64 shards = c.Tx.GetCreateColumnStore().GetColumnShardCount();
        checks
            .ShardsLimit(shards)
            .PathShardsLimit(shards);
    }

    static TChecked<TNewStore> Check(const TCheckContext& c) {
        TNewStore result{.Store = std::make_shared<TOlapStoreInfo>(), .Channels = {}};
        TParseErrors errors;
        if (!result.Store->ParseFromRequest(c.Tx.GetCreateColumnStore(), errors)) {
            return errors.Refusal();
        }
        TString error;
        if (!NOlap::CheckLimits(c.Parent.DomainInfo()->GetSchemeLimits(), result.Store, error)) {
            return TRefusal{StatusSchemeError, error};
        }
        if (!c.Raw()->GetOlapChannelsBindings(c.Target.GetPathIdForDomain(), result.Store->GetStorageConfig(), result.Channels, error)) {
            return TRefusal{StatusInvalidParameter, error};
        }
        return result;
    }

    static void Apply(TApplyContext& c, TNewStore& data) {
        TVector<TShardIdx> shards(data.Store->GetColumnShards().size());
        for (auto& shard : shards) {
            shard = c.Changes.CreateShard(*c.TxState,
                TShardInfo::ColumnShardInfo(c.Id.GetTxId(), c.PathId()).WithBindedChannels(data.Channels));
        }
        data.Store->ApplySharding(shards);
        c.SS.SetPartitioning(c.PathId(), data.Store);

        auto pending = std::make_shared<TOlapStoreInfo>();
        pending->AlterData = data.Store;
        c.Changes.Create(c.PathId(), pending);
    }

    static void OnPlan(TStepContext& c) {
        c.Changes.Replace(c.PathId(), c.SS.OlapStores.at(c.PathId())->AlterData);
        ++c.Changes.EditPath(c.PathId()).DirAlterVersion;
    }
};

struct TAlterStoreShards {
    static void Fill(TStepContext& c, NKikimrTxColumnShard::TSchemaTxBody& body) {
        const auto& store = *c.SS.OlapStores.at(c.PathId());
        const auto& altered = *store.AlterData;

        auto& alter = *body.MutableAlterStore();
        alter.SetStorePathId(c.PathId().LocalPathId);
        for (const auto& preset : store.GetDescription().GetSchemaPresets()) {
            if (!altered.SchemaPresets.contains(preset.GetId())) {
                alter.AddDroppedSchemaPresets(preset.GetId());
            }
        }

        THashSet<ui32> updated;
        for (const auto& preset : altered.AlterBody->GetAlterSchemaPresets()) {
            updated.insert(altered.SchemaPresetByName.at(preset.GetName()));
        }
        for (const auto& preset : altered.GetDescription().GetSchemaPresets()) {
            if (updated.contains(preset.GetId())) {
                *alter.AddSchemaPresets() = preset;
            }
        }
    }
};

// The description of a table shows the preset of its store: publishes all tables in batches, then waits for the shards.
class TPublishTablesAndWait : public NStep::TWaitColumnShards<>::TState {
    using TBase = NStep::TWaitColumnShards<>::TState;
    static constexpr ui32 BatchSize = 100;

    std::optional<TVector<TPathId>> Tables;

public:
    using TBase::TBase;

    bool ProgressState(TOperationContext& context) override {
        TChanges changes(context, Id);
        TStepContext step(context, Id, changes);
        if (!Tables) {
            const auto& all = context.SS->OlapStores.at(step.PathId())->ColumnTables;
            Tables.emplace(all.begin(), all.end());
        }
        for (ui32 published = 0; !Tables->empty() && published < BatchSize; Tables->pop_back()) {
            const auto table = TObjectFacts<TColumnTableInfo>::Find(*context.SS, Tables->back());
            if (table && !table->AlterData && !context.SS->PathsById.at(Tables->back())->Dropped()) {
                changes.Publish(Tables->back());
                ++published;
            }
        }
        changes.Commit();
        if (!Tables->empty()) {
            context.OnComplete.ActivateTx(Id);
            return false;
        }
        return TBase::ProgressState(context);
    }
};

struct TAlterStore {
    static constexpr TPartDesc Desc{
        .Name = "TAlterOlapStore",
        .Type = TTxState::TxAlterOlapStore,
        .Kind = EKind::Alter,
        .Target = NKikimrSchemeOp::EPathTypeColumnStore,
    };
    using TObject = TOlapStoreInfo;
    using TSteps = TChain<
        NStep::TProposeToColumnShards<TAlterStoreShards>,
        NStep::TPlan<NStep::EPlan::WithShards>,
        NStep::TOwn<TTxState::ProposedWaitParts, TPublishTablesAndWait>,
        NStep::TDone>;

    static TString Name(const TTxTransaction& tx) {
        return tx.GetAlterColumnStore().GetName();
    }

    static bool ChangesCompression(const NKikimrSchemeOp::TAlterColumnStore& alter) {
        return AnyOf(alter.GetAlterSchemaPresets(), [](const auto& preset) {
            return AnyOf(preset.GetAlterSchema().GetAlterColumns(), [](const auto& column) { return column.HasSerializer(); });
        });
    }

    static std::optional<TRefusal> CheckRequest(const TCheckContext& c) {
        const auto& alter = c.Tx.GetAlterColumnStore();
        if (!alter.HasName()) {
            return TRefusal{StatusInvalidParameter, "No store name in Alter"};
        }
        if (!AppData()->FeatureFlags.GetEnableOlapCompression() && ChangesCompression(alter)) {
            return TRefusal{StatusPreconditionFailed, "Compression is disabled for OLAP tables"};
        }
        for (const auto& preset : alter.GetAddSchemaPresets()) {
            if (const auto columns = NOlap::CheckColumns(preset.GetSchema().GetColumns(), AppData()); !columns) {
                return TRefusal{StatusSchemeError, columns.error()};
            }
        }
        for (const auto& preset : alter.GetAlterSchemaPresets()) {
            if (const auto columns = NOlap::CheckColumns(preset.GetAlterSchema().GetAddColumns(), AppData()); !columns) {
                return TRefusal{StatusInvalidParameter, columns.error()};
            }
        }
        return std::nullopt;
    }

    static void TargetRule(const TCheckContext&, const TPath::TChecker& checks) {
        checks
            .NotEmpty()
            .NotUnderDomainUpgrade()
            .IsAtLocalSchemeShard()
            .IsResolved()
            .NotDeleted()
            .IsOlapStore()
            .NotUnderOperation();
    }

    static TChecked<TOlapStoreInfo::TPtr> BuildAltered(const TOlapStoreInfo& store, const NKikimrSchemeOp::TAlterColumnStore& alter) {
        if (alter.RemoveSchemaPresetsSize()) {
            return TRefusal{StatusInvalidParameter, "Removing schema presets is not supported yet"};
        }
        if (alter.AddSchemaPresetsSize()) {
            return TRefusal{StatusInvalidParameter, "Adding schema presets is not supported yet"};
        }
        if (alter.RESERVED_RemoveTtlSettingsPresetsSize() || alter.RESERVED_AlterTtlSettingsPresetsSize() || alter.RESERVED_AddTtlSettingsPresetsSize()) {
            return TRefusal{StatusInvalidParameter, "TTL presets are not supported"};
        }

        auto altered = TOlapStoreInfo::BuildStoreWithAlter(store, alter);
        THashSet<TString> names;
        for (const auto& preset : alter.GetAlterSchemaPresets()) {
            const TString& name = preset.GetName();
            if (!names.insert(name).second) {
                return TRefusal{StatusInvalidParameter, TStringBuilder() << "Cannot alter schema preset '" << name << "' multiple times"};
            }
            if (!store.SchemaPresetByName.contains(name)) {
                return TRefusal{StatusInvalidParameter, TStringBuilder() << "Cannot alter unknown schema preset '" << name << "'"};
            }
            TOlapSchemaUpdate update;
            TParseErrors errors;
            if (!update.Parse(preset.GetAlterSchema(), errors) || !altered->UpdatePreset(name, update, errors)) {
                return errors.Refusal();
            }
        }
        return altered;
    }

    static TChecked<TOlapStoreInfo::TPtr> Check(const TCheckContext& c) {
        const auto& store = *c.SS.OlapStores.at(c.Target->PathId);
        if (!store.ColumnTablesUnderOperation.empty()) {
            return TRefusal{StatusMultipleModifications, "Store has unfinished table operations"};
        }
        if (store.GetAlterVersion() == 0) {
            return TRefusal{StatusMultipleModifications, "Store is not created yet"};
        }
        if (store.AlterData) {
            return TRefusal{StatusMultipleModifications, "There's another Alter in flight"};
        }

        auto result = BuildAltered(store, c.Tx.GetAlterColumnStore());
        if (std::holds_alternative<TRefusal>(result)) {
            return result;
        }
        const auto& altered = std::get<TOlapStoreInfo::TPtr>(result);

        for (const auto& tableId : altered->ColumnTables) {
            const auto& table = c.SS.ColumnTables.GetVerifiedPtr(tableId)->Description;
            TParseErrors errors;
            if (table.HasTtlSettings()
                && !altered->GetPresetVerified(table.GetSchemaPresetId()).ValidateTtlSettings(table.GetTtlSettings(), c.Operation, errors))
            {
                return errors.Refusal();
            }
        }

        if (!AppData()->FeatureFlags.GetEnableSparsedColumns()) {
            for (const auto& [_, preset] : altered->SchemaPresets) {
                for (const auto& [_, column] : preset.GetColumns().GetColumns()) {
                    if (column.GetAccessorConstructor().GetClassName() == NArrow::NAccessor::TGlobalConst::SparsedDataAccessorName) {
                        return TRefusal{StatusSchemeError, "schema update error: sparsed columns are disabled"};
                    }
                }
            }
        }

        if (TString error; !NOlap::CheckLimits(c.Parent.DomainInfo()->GetSchemeLimits(), altered, error)) {
            return TRefusal{StatusSchemeError, error};
        }
        return result;
    }

    static void Apply(TApplyContext& c, TOlapStoreInfo::TPtr& altered) {
        auto& store = c.Changes.Edit<TOlapStoreInfo>(c.PathId());
        store.AlterData = altered;
        for (const auto& shard : store.GetColumnShards()) {
            c.Changes.UseShard(*c.TxState, shard, TTxState::ConfigureParts);
        }
    }

    static void OnPlan(TStepContext& c) {
        const auto store = c.SS.OlapStores.at(c.PathId());
        const auto altered = store->AlterData;
        altered->AlterBody.Clear();
        altered->ColumnTables = store->ColumnTables;
        altered->ColumnTablesUnderOperation = store->ColumnTablesUnderOperation;
        altered->Stats = store->Stats;
        c.Changes.Replace(c.PathId(), altered);
        ++c.Changes.EditPath(c.PathId()).DirAlterVersion;
        c.Changes.ChildrenChanged(c.ParentPathId());
    }
};

// Nothing is sent to the tablets before the plan step.
struct TNoWork {
    static void Run(TStepContext&) {}
};

struct TRemoveStore {
    static void Run(TStepContext& c) {
        c.Changes.Remove<TOlapStoreInfo>(c.PathId());
        for (const auto& shard : c.TxState.Shards) {
            c.Operation.OnComplete.DeleteShard(shard.Idx);
        }
    }
};

struct TDropStore : TParentOfDropped {
    static constexpr TPartDesc Desc{
        .Name = "TDropOlapStore",
        .Type = TTxState::TxDropOlapStore,
        .Kind = EKind::Drop,
        .Target = NKikimrSchemeOp::EPathTypeColumnStore,
    };
    using TObject = void; // TRemoveStore erases it
    // The part ends after ProposedDeleteParts, Done is not stored.
    using TSteps = TChain<
        NStep::TLocal<TTxState::DropParts, TNoWork>,
        NStep::TPlan<>,
        NStep::TWaitColumnShards<>,
        NStep::TLocal<TTxState::ProposedDeleteParts, TRemoveStore>>;

    static void TargetRule(const TCheckContext&, const TPath::TChecker& checks) {
        checks
            .NotEmpty()
            .NotUnderDomainUpgrade()
            .IsAtLocalSchemeShard()
            .IsResolved()
            .NotDeleted()
            .IsOlapStore()
            .NotUnderDeleting()
            .NotUnderOperation()
            .NotChildren(StatusNameConflict);
    }

    // The last operation in the store, the drop goes after it.
    static TChecked<TTxId> Check(const TCheckContext& c) {
        if (!c.SS.OlapStores.at(c.Target->PathId)->ColumnTables.empty()) {
            return TRefusal{StatusPreconditionFailed, "OlapStore cannot be dropped until all tables are dropped"};
        }
        return c.Target->LastTxId;
    }

    static void Apply(TApplyContext& c, TTxId& last) {
        c.OnComplete.Dependence(last, c.Id.GetTxId());
        for (const auto& shard : c.SS.OlapStores.at(c.PathId())->GetColumnShards()) {
            c.Changes.UseShard(*c.TxState, shard, TTxState::DropParts);
        }
    }

    static void OnForceDrop(TStepContext& c) {
        if (c.Target->Dropped()) { // the force drop does not see it any more, the core deletes the tablets
            c.Changes.Remove<TOlapStoreInfo>(c.PathId());
        }
    }
};

} // namespace

DECL_REQUEST_NAME(ESchemeOpCreateColumnStore, CreateColumnStore)
DECL_PART_FACTORY(CreateNewOlapStore, TCreateStore)
DECL_PART_FACTORY(CreateAlterOlapStore, TAlterStore)
DECL_PART_FACTORY(CreateDropOlapStore, TDropStore)

} // namespace NKikimr::NSchemeShard
