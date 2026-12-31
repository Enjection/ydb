#include "column_common.h"

#include <ydb/core/mind/hive/hive.h>
#include <ydb/core/tx/schemeshard/olap/operations/alter/abstract/object.h>
#include <ydb/core/tx/schemeshard/olap/operations/alter/abstract/update.h>
#include <ydb/core/tx/schemeshard/olap/statistics/schema.h>
#include <ydb/core/tx/schemeshard/olap/statistics/update.h>
#include <ydb/core/tx/sharding/sharding.h>

namespace NKikimr::NSchemeShard {

namespace {

using namespace NDecl;
using enum NKikimrScheme::EStatus;

constexpr ui32 DefaultShardsCount = 64;

// Data sources of the tiers. A force drop does not look at the references: a source can be gone.
TSet<TPathId> TierSources(TSchemeShard& ss, const TColumnTableInfo& table) {
    TSet<TPathId> result;
    for (const auto& tier : table.GetUsedTiers()) {
        const auto path = TPath::Resolve(tier, &ss);
        if (path.IsResolved() && ss.ExternalDataSources.contains(path.Base()->PathId)) {
            result.insert(path.Base()->PathId);
        }
    }
    return result;
}

void AddTierReferences(TApplyContext& c, const TColumnTableInfo& table) {
    for (const auto& source : TierSources(c.SS, table)) {
        c.Changes.Edit<TExternalDataSourceInfo>(source);
        c.SS.AddExternalDataSourceReference(source, c.Target);
    }
}

// Operations of one store go one after another.
void EnterStore(TApplyContext& c, const TPathId& storeId) {
    c.OnComplete.Dependence(c.SS.PathsById.at(storeId)->LastTxId, c.Id.GetTxId());
    c.Changes.EditPath(storeId).LastTxId = c.Id.GetTxId();

    const auto id = c.PathId();
    auto& store = *c.SS.OlapStores.at(storeId);
    const bool isNew = store.ColumnTables.insert(id).second;
    store.ColumnTablesUnderOperation.insert(id);
    c.Changes.OnUndo([storeId, id, isNew](TSchemeShard& ss) {
        auto& store = *ss.OlapStores.at(storeId);
        store.ColumnTablesUnderOperation.erase(id);
        if (isNew) {
            store.ColumnTables.erase(id);
        }
    });
}

void UseTablets(TApplyContext& c, const auto& tablets, TTxState::ETxState step) {
    for (const ui64 tablet : tablets) {
        c.Changes.UseShard(*c.TxState, c.SS.TabletIdToShardIdx.at(TTabletId(tablet)), step);
    }
}

// The path of the operation is not the owner of the tablet.
void UseTabletOfOther(TApplyContext& c, const TShardIdx& shard, TTxState::ETxState step) {
    c.Changes.UseSharedShard(*c.TxState, shard, step);
    const auto* users = c.SS.SharedShards.FindPtr(shard);
    if (users && users->contains(c.PathId())) {
        c.Propose.MemChanges.GrabSharedShard(&c.SS, shard, c.PathId());
    } else {
        c.Propose.MemChanges.GrabNewSharedShard(&c.SS, shard, c.PathId());
    }
    c.SS.SharedShards[shard][c.PathId()] = c.Id.GetTxId();
    c.Propose.DbChanges.PersistSharedShard(shard, c.PathId(), c.Id.GetTxId());
}

struct TNewTable {
    TColumnTableInfo::TPtr Table = std::make_shared<TColumnTableInfo>();
    TPathId StoreId = InvalidPathId; // invalid for a standalone table
    bool IsNewGroup = false;         // Hive has to balance these tablets together
    TChannelsBindings Channels;
};

// What a standalone table and a table of a store have in common.
bool FillTable(const TCheckContext& c, const TOlapSchema& schema, NKikimrSchemeOp::TColumnTableDescription& table, IErrorCollector& errors) {
    const auto& request = c.Tx.GetCreateColumnTable();
    table.SetName(request.GetName());
    if (request.HasTtlSettings()) {
        if (!schema.ValidateTtlSettings(request.GetTtlSettings(), c.Operation, errors)) {
            return false;
        }
        *table.MutableTtlSettings() = request.GetTtlSettings();
        table.MutableTtlSettings()->SetVersion(1);
    }

    auto& sharding = *table.MutableSharding();
    sharding = request.GetSharding();
    if (!sharding.HasRandomSharding() && !sharding.GetHashSharding().HasFunction()) {
        sharding.MutableHashSharding()->SetFunction(NKikimrSchemeOp::TColumnTableSharding::THashSharding::HASH_FUNCTION_CONSISTENCY_64);
    }
    if (sharding.HasHashSharding() && !sharding.GetHashSharding().ColumnsSize()) {
        for (const auto id : schema.GetColumns().GetKeyColumnIds()) {
            sharding.MutableHashSharding()->AddColumns(schema.GetColumns().GetByIdVerified(id)->GetName());
        }
    }
    if (const auto status = NSharding::IShardingBase::ValidateBehaviour(schema, sharding); status.IsFail()) {
        errors.AddError(status.GetErrorMessage());
        return false;
    }
    return true;
}

TChecked<TNewTable> NewTableInStore(const TCheckContext& c, const TPath& storePath, ui32 shardsCount) {
    const auto& request = c.Tx.GetCreateColumnTable();
    const auto& store = *c.SS.OlapStores.at(storePath->PathId);
    if (shardsCount > store.GetColumnShards().size()) {
        return TRefusal{StatusSchemeError, TStringBuilder() << "Cannot create table with " << shardsCount
            << " column shards, only " << store.GetColumnShards().size() << " are available"};
    }
    const auto* preset = store.GetPresetOptional(request);
    if (!preset) {
        return TRefusal{StatusSchemeError, "preset not found in tables store"};
    }
    // A preset persisted by an older version may still contain PG columns.
    for (const auto& [_, column] : preset->GetColumns().GetColumns()) {
        if (column.GetType().GetTypeId() == NScheme::NTypeIds::Pg) {
            return TRefusal{StatusSchemeError, TStringBuilder() << "Type '" << column.GetTypeName()
                << "' specified for column '" << column.GetName() << "' is not supported for column tables"};
        }
    }

    TNewTable result{.StoreId = storePath->PathId};
    auto& table = result.Table->Description;
    TParseErrors errors;
    if ((request.HasSchema() && !preset->ValidateForStore(request.GetSchema(), errors)) || !FillTable(c, *preset, table, errors)) {
        return errors.Refusal();
    }
    table.SetSchemaPresetId(preset->GetId());
    table.SetSchemaPresetName(preset->GetName());

    const auto tablets = TColumnTablesLayout::ShardIdxToTabletId(store.GetColumnShards(), c.SS);
    auto layout = store.GetTablesLayoutPolicy()->Layout(c.SS.ColumnTables.GetTablesLayout(tablets), shardsCount);
    if (layout.IsFail()) {
        return TRefusal{StatusSchemeError, layout.GetErrorMessage()};
    }
    result.IsNewGroup = layout->GetIsNewGroup();
    for (const ui64 tablet : layout->GetTabletIds()) {
        table.MutableSharding()->AddColumnShards(tablet);
    }
    if (const auto sharding = NSharding::IShardingBase::BuildFromProto(*preset, table.GetSharding()); sharding.IsFail()) {
        return TRefusal{StatusSchemeError, sharding.GetErrorMessage()};
    }
    return result;
}

TChecked<TNewTable> NewStandaloneTable(const TCheckContext& c) {
    const auto& request = c.Tx.GetCreateColumnTable();
    const ui64 columns = request.GetSchema().ColumnsSize();
    const ui64 limit = c.Parent.DomainInfo()->GetSchemeLimits().MaxColumnTableColumns;
    if (columns > limit) {
        return TRefusal{StatusSchemeError, TStringBuilder() << "Too many columns. new: " << columns << ". Limit: " << limit};
    }
    if (request.HasSchemaPresetName() || request.HasSchemaPresetId()) {
        return TRefusal{StatusSchemeError, "Schema presets are not supported for standalone column tables"};
    }
    if (!request.HasSchema()) {
        return TRefusal{StatusSchemeError, "No schema for column table specified"};
    }

    TNewTable result;
    auto& table = result.Table->Description;
    TParseErrors errors;
    TOlapSchema schema;
    TOlapMultiColumnStatisticsUpdate statisticsUpdate;
    TOlapMultiColumnStatisticsDescription statistics;
    if (!schema.ParseFromProto(request.GetSchema(), errors, AppData()->ColumnShardConfig.GetAllowNullableColumnsInPK())
        || !statisticsUpdate.Parse(request, errors)
        || !statistics.ApplyUpdate(schema, statisticsUpdate, errors)
        || !FillTable(c, schema, table, errors))
    {
        return errors.Refusal();
    }
    const auto& storage = request.GetStorageConfig();
    table.MutableStorageConfig()->SetDataChannelCount(storage.HasDataChannelCount() ? storage.GetDataChannelCount() : 64);
    schema.Serialize(*table.MutableSchema());
    statistics.Serialize(table);

    if (TString error; !c.Raw()->GetOlapChannelsBindings(c.Target.GetPathIdForDomain(), table.GetStorageConfig(), result.Channels, error)) {
        return TRefusal{StatusInvalidParameter, error};
    }
    return result;
}

struct TCreateTableOnShards {
    static constexpr bool NewShards = true;

    static void Fill(TStepContext& c, NKikimrTxColumnShard::TSchemaTxBody& body) {
        const auto& table = *c.SS.ColumnTables.GetVerifiedPtr(c.PathId())->AlterData;
        const auto& description = table.Description;

        NKikimrTxColumnShard::TCreateTable* create = nullptr;
        if (table.IsStandalone()) {
            auto& init = *body.MutableInitShard();
            init.SetDataChannelCount(description.GetStorageConfig().GetDataChannelCount());
            init.SetOwnerPathId(c.PathId().LocalPathId);
            init.SetOwnerPath(c.Target.PathString());
            create = init.AddTables();
            *create->MutableSchema() = description.GetSchema();
        } else {
            create = body.MutableEnsureTables()->AddTables();
            if (description.HasSchemaPresetVersionAdj()) {
                create->SetSchemaPresetVersionAdj(description.GetSchemaPresetVersionAdj());
            }
            c.SS.OlapStores.at(table.GetOlapStorePathIdVerified())->GetPresetVerified(description.GetSchemaPresetId())
                .Serialize(*create->MutableSchemaPreset());
        }
        create->SetPathId(c.PathId().LocalPathId);
        if (description.HasTtlSettings()) {
            *create->MutableTtlSettings() = description.GetTtlSettings();
        }
    }
};

// Hive balances the tablets of a new group together. Nobody waits for its answer.
struct TTellHiveAboutGroup {
    static void Before(TStepContext& c) {
        if (!c.TxState.NeedUpdateObject) {
            return;
        }
        auto event = MakeHolder<TEvHive::TEvUpdateTabletsObject>();
        for (const auto& shard : c.TxState.Shards) {
            event->Record.AddTabletIds(ui64(c.SS.ShardInfos.at(shard.Idx).TabletID));
        }
        event->Record.SetObjectId(TSimpleRangeHash{}(event->Record.GetTabletIds()));
        event->Record.SetTxId(ui64(c.Id.GetTxId()));
        event->Record.SetTxPartId(c.Id.GetSubTxId());
        c.Operation.OnComplete.BindMsgToPipe(c.Id, c.SS.ResolveHive(c.PathId()), c.PathId(), event.Release());
    }
};

struct TCreateColumnTable : TParentIsDirectory {
    static constexpr TPartDesc Desc{
        .Name = "TCreateColumnTable",
        .Type = TTxState::TxCreateColumnTable,
        .Kind = EKind::Create,
        .Target = NKikimrSchemeOp::EPathTypeColumnTable,
    };
    using TObject = TColumnTableInfo;
    using TSteps = TChain<
        NStep::TCreateShards, // passes at once in a store
        NStep::TProposeToColumnShards<TCreateTableOnShards>,
        NStep::TPlan<NStep::EPlan::WithShards>,
        NStep::TWaitColumnShards<TTellHiveAboutGroup>,
        NStep::TDone>;

    static TString Name(const TTxTransaction& tx) {
        return tx.GetCreateColumnTable().GetName();
    }

    static ui32 ShardsCount(const TTxTransaction& tx) {
        const auto& request = tx.GetCreateColumnTable();
        return request.HasColumnShardCount() ? Max<ui32>(1, request.GetColumnShardCount()) : DefaultShardsCount;
    }

    static std::optional<TRefusal> CheckRequest(const TCheckContext& c) {
        const auto& request = c.Tx.GetCreateColumnTable();
        if (AppData()->ColumnShardConfig.GetDisabledOnSchemeShard() && c.SS.ColumnTables.empty()) {
            return TRefusal{StatusPreconditionFailed, "OLAP schema operations are not supported"};
        }
        if (request.GetSharding().ColumnShardsSize()) {
            return TRefusal{StatusPreconditionFailed, "Incoming tx message has initialized shard ids"};
        }
        if (const auto columns = NOlap::CheckColumns(request.GetSchema().GetColumns(), AppData()); !columns) {
            return TRefusal{StatusSchemeError, columns.error()};
        }
        return std::nullopt;
    }

    static void CheckTarget(const TCheckContext& c, const TPath::TChecker& checks) {
        const ui32 newShards = c.Parent.FindOlapStore() ? 0 : ShardsCount(c.Tx);
        checks
            .ShardsLimit(newShards)
            .PathShardsLimit(newShards);
    }

    static TChecked<TNewTable> Check(const TCheckContext& c) {
        const auto store = c.Parent.FindOlapStore();
        if (store) {
            const auto checks = store.Check();
            checks
                .NotUnderDomainUpgrade()
                .IsAtLocalSchemeShard()
                .IsResolved()
                .NotDeleted()
                .NotUnderDeleting()
                .IsOlapStore()
                .NotUnderOperation();
            if (!checks) {
                return TRefusal::From(checks);
            }
        }
        auto result = store ? NewTableInStore(c, store, ShardsCount(c.Tx)) : NewStandaloneTable(c);
        if (auto* data = std::get_if<TNewTable>(&result)) {
            data->Table->AlterVersion = 1;
            data->Table->Description.SetColumnShardCount(ShardsCount(c.Tx));
        }
        return result;
    }

    static void Apply(TApplyContext& c, TNewTable& data) {
        auto pending = std::make_shared<TColumnTableInfo>();
        pending->AlterData = data.Table;
        if (data.StoreId) {
            pending->SetOlapStorePathId(data.StoreId);
            data.Table->SetOlapStorePathId(data.StoreId);
            c.TxState->NeedUpdateObject = data.IsNewGroup;
            UseTablets(c, data.Table->GetColumnShards(), TTxState::ConfigureParts);
            EnterStore(c, data.StoreId);
        } else {
            auto& sharding = data.Table->StandaloneSharding.ConstructInPlace();
            for (ui32 i = 0; i < ShardsCount(c.Tx); ++i) {
                *sharding.AddColumnShards() = c.Changes.CreateShard(*c.TxState,
                    TShardInfo::ColumnShardInfo(c.Id.GetTxId(), c.PathId()).WithBindedChannels(data.Channels)).SerializeToProto();
            }
            pending->StandaloneSharding = sharding; // a force drop must not look for a store
            c.SS.SetPartitioning(c.PathId(), data.Table);
        }
        c.Changes.Create(c.PathId(), pending);
        AddTierReferences(c, *data.Table);
    }

    static void OnPlan(TStepContext& c) {
        c.Changes.Edit<TColumnTableInfo>(c.PathId());
        auto table = c.SS.ColumnTables.TakeAlterVerified(c.PathId());
        if (table->IsStandalone()) {
            table->SetColumnShards(TColumnTablesLayout::ShardIdxToTabletId(table->BuildOwnedColumnShardsVerified(), c.SS));
        }
        ++c.Changes.EditPath(c.PathId()).DirAlterVersion;
    }
};

// What the alter changes and how is in olap/operations/alter.
struct TTableUpdate {
    std::shared_ptr<NOlap::NAlter::ISSEntity> Table;
    std::shared_ptr<NOlap::NAlter::ISSEntityUpdate> Update;

    static TTableUpdate Restore(TStepContext& c) {
        TTableUpdate result{.Table = NOlap::NAlter::ISSEntity::GetEntityVerified(c.Operation, c.Target), .Update = nullptr};
        result.Update = result.Table->RestoreUpdateVerified({result.Table.get(), &c.Operation, ui64(c.Id.GetTxId())});
        return result;
    }
};

struct TAlterTableOnShards {
    static auto ForTablet(TStepContext& c, const TMessageSeqNo& seqNo) {
        return [table = TTableUpdate::Restore(c), seqNo](ui64 tablet) {
            return std::make_pair(table.Update->GetShardTransactionKind(), table.Update->GetShardTxBodyString(tablet, seqNo));
        };
    }
};

struct TAlterColumnTable {
    static constexpr TPartDesc Desc{
        .Name = "TAlterColumnTable",
        .Type = TTxState::TxAlterColumnTable,
        .Kind = EKind::Alter,
        .Target = NKikimrSchemeOp::EPathTypeColumnTable,
    };
    using TObject = TColumnTableInfo;
    using TSteps = TChain<
        NStep::TProposeToColumnShards<TAlterTableOnShards>,
        NStep::TPlan<NStep::EPlan::WithShards>,
        NStep::TWaitColumnShards<>,
        NStep::TDone>;

    static TString Name(const TTxTransaction& tx) {
        return tx.HasAlterColumnTable() ? tx.GetAlterColumnTable().GetName() : tx.GetAlterTable().GetName();
    }

    static std::optional<TRefusal> CheckRequest(const TCheckContext& c) {
        const auto& alter = c.Tx.GetAlterColumnTable();
        if (alter.HasReshardColumnTable() && !AppData()->FeatureFlags.GetEnableAlterShardingInColumnShard()) {
            return TRefusal{StatusPreconditionFailed, "Alter sharding is disabled for OLAP tables"};
        }
        if (const auto columns = NOlap::CheckColumns(alter.GetAlterSchema().GetAddColumns(), AppData()); !columns) {
            return TRefusal{StatusInvalidParameter, columns.error()};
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
            .IsColumnTable()
            .NotReadOnlyColumnTable()
            .NotUnderOperation();
    }

    static TChecked<TTableUpdate> Check(const TCheckContext& c) {
        TTableUpdate result{.Table = NOlap::NAlter::ISSEntity::GetEntityVerified(c.Operation, c.Target), .Update = nullptr};
        const NOlap::NAlter::TUpdateInitializationContext context(result.Table.get(), &c.Operation, &c.Tx, ui64(c.Id.GetTxId()));
        auto update = result.Table->CreateUpdate(context);
        if (update.IsFail()) {
            return TRefusal{context.GetErrorStatus() == StatusInvalidParameter ? StatusInvalidParameter : StatusSchemeError, update.GetErrorMessage()};
        }
        result.Update = update.DetachResult();
        return result;
    }

    static void Start(TApplyContext& c, TTableUpdate& data) {
        data.Update->Start({&c.Target, &c.Propose}).Validate();
    }

    // Statistics and resharding do not need the tablets.
    static std::optional<NKikimrScheme::EStatus> ApplyNow(TApplyContext& c, TTableUpdate& data) {
        if (!data.Update->GetShardIds().empty()) {
            return std::nullopt;
        }
        Start(c, data);
        data.Update->Finish({&c.Target, &c.Propose, {}}).Validate();

        const auto& alter = c.Tx.GetAlterColumnTable();
        const auto& common = c.Tx.GetAlterTable();
        const bool statistics = c.Tx.HasAlterColumnTable()
            ? alter.UpsertMultiColumnStatisticsSize() || alter.DropMultiColumnStatisticsSize()
            : common.MultiColumnStatisticsSize() || common.DropMultiColumnStatisticsSize();
        if (!statistics) {
            return StatusSuccess;
        }
        c.Changes.Publish(c.PathId()); // the client is told after the publication
        return StatusAccepted;
    }

    static void Apply(TApplyContext& c, TTableUpdate& data) {
        UseTablets(c, data.Update->GetShardIds(), TTxState::ConfigureParts);
        Start(c, data);
    }

    static void OnPlan(TStepContext& c) {
        const NKikimr::NOlap::TSnapshot snapshot(ui64(c.Step), ui64(c.Id.GetTxId()));
        TTableUpdate::Restore(c).Update->Finish({&c.Target, &c.Operation, snapshot}).Validate();
        ++c.Changes.EditPath(c.PathId()).DirAlterVersion;
        c.Changes.ChildrenChanged(c.ParentPathId());
    }
};

struct TDropTableOnShards {
    static void Fill(TStepContext& c, NKikimrTxColumnShard::TSchemaTxBody& body) {
        body.MutableDropTable()->SetPathId(c.PathId().LocalPathId);
    }
};

struct TRemoveColumnTable {
    static void Unshare(TStepContext& c, const TShardIdx& shard, const TPathId& user) {
        auto& users = c.SS.SharedShards.at(shard);
        users.erase(user);
        if (users.empty()) {
            c.SS.SharedShards.erase(shard);
        }
        c.Changes.Rows([shard, user](TSchemeShard& ss, NIceDb::TNiceDb& db) { ss.PersistRemoveSharedShard(db, shard, user); });
    }

    // Copies read the same tablets. The last user deletes them.
    static void LeaveShards(TStepContext& c) {
        const auto id = c.PathId();
        std::optional<TPathId> heir; // one copy gets all tablets
        for (const auto& [shard, _type, _step, _range] : c.TxState.Shards) {
            if (c.SS.ShardInfos.at(shard).PathId != id) {
                Unshare(c, shard, id);
                continue;
            }
            const auto* users = c.SS.SharedShards.FindPtr(shard);
            if (!users) {
                c.Operation.OnComplete.DeleteShard(shard);
                continue;
            }
            if (!heir) {
                heir = users->begin()->first;
            }
            c.Changes.EditShard(shard).PathId = *heir;
            c.SS.PathsById.at(*heir)->IncShardsInside();
            c.SS.PathsById.at(id)->DecShardsInside();
            c.SS.IncrementPathDbRefCount(*heir);
            c.SS.DecrementPathDbRefCount(id);
            Unshare(c, shard, *heir);
        }
    }

    static void Run(TStepContext& c) {
        const auto id = c.PathId();
        if (!c.Target->Dropped()) { // old releases dropped it at the plan step
            c.Changes.DropPath(id, c.TxState.PlanStep);
        }
        const auto table = c.SS.ColumnTables.GetVerifiedPtr(id);
        for (const auto& source : TierSources(c.SS, *table)) {
            c.Changes.Edit<TExternalDataSourceInfo>(source);
            c.SS.RemoveExternalDataSourceReference(source, id);
        }
        c.Changes.Remove<TColumnTableInfo>(id);
        if (table->IsStandalone()) {
            LeaveShards(c);
        }
    }
};

struct TDropColumnTable : TParentOfDropped {
    static constexpr TPartDesc Desc{
        .Name = "TDropColumnTable",
        .Type = TTxState::TxDropColumnTable,
        .Kind = EKind::Drop,
        .Target = NKikimrSchemeOp::EPathTypeColumnTable,
    };
    static constexpr bool DropLater = true; // the name is free when the tablets have finished
    using TObject = void; // TRemoveColumnTable erases it
    // The part ends after ProposedDeleteParts, Done is not stored.
    using TSteps = TChain<
        NStep::TProposeToColumnShards<TDropTableOnShards, TTxState::DropParts>,
        NStep::TPlan<NStep::EPlan::WithShards>,
        NStep::TWaitColumnShards<>,
        NStep::TLocal<TTxState::ProposedDeleteParts, TRemoveColumnTable>>;

    static void TargetRule(const TCheckContext&, const TPath::TChecker& checks) {
        checks
            .NotEmpty()
            .NotUnderDomainUpgrade()
            .IsAtLocalSchemeShard()
            .IsResolved()
            .NotDeleted()
            .IsColumnTable()
            .NotUnderDeleting()
            .NotUnderOperation();
    }

    static TChecked<> Check(const TCheckContext& c) {
        const auto table = c.SS.ColumnTables.GetVerifiedPtr(c.Target->PathId);
        if (!table->IsStandalone()) {
            const auto store = c.Resolve(table->GetOlapStorePathIdVerified());
            const auto checks = store.Check();
            checks
                .NotEmpty()
                .IsResolved()
                .IsOlapStore()
                .NotUnderOperation();
            if (!checks) {
                return TRefusal::From(checks);
            }
        }
        return TNothing{};
    }

    static void Apply(TApplyContext& c, TNothing&) {
        const auto table = c.SS.ColumnTables.GetVerifiedPtr(c.PathId());
        if (!table->IsStandalone()) {
            EnterStore(c, table->GetOlapStorePathIdVerified());
            UseTablets(c, table->GetColumnShards(), TTxState::DropParts);
            return;
        }
        for (const auto& shard : table->BuildOwnedColumnShardsVerified()) {
            if (c.SS.ShardInfos.at(shard).PathId == c.PathId()) {
                c.Changes.UseShard(*c.TxState, shard, TTxState::DropParts);
            } else {
                UseTabletOfOther(c, shard, TTxState::DropParts);
            }
        }
    }
};

struct TCopyTableOnShards {
    static void Fill(TStepContext& c, NKikimrTxColumnShard::TSchemaTxBody& body) {
        auto& copy = *body.MutableCopyTable();
        copy.SetSrcPathId(c.TxState.SourcePathId.LocalPathId);
        copy.SetDstPathId(c.PathId().LocalPathId);
    }
};

struct TAskAgainAfterRestart {
    static constexpr bool Repeats = true;
};

// A copy for a backup. It has no tablets of its own and reads those of the source.
struct TReadOnlyCopyColumnTable {
    static constexpr TPartDesc Desc{
        .Name = "TReadOnlyCopyColumnTable",
        .Type = TTxState::TxReadOnlyCopyColumnTable,
        .Kind = EKind::Create,
        .Target = NKikimrSchemeOp::EPathTypeColumnTable,
    };
    using TObject = TColumnTableInfo;
    using TSteps = TChain<
        NStep::TProposeToColumnShards<TCopyTableOnShards>,
        NStep::TPlan<NStep::EPlan::WithShards>,
        NStep::TWaitColumnShards<TAskAgainAfterRestart>,
        NStep::TWaitPublication,
        NStep::TDone>;

    static TPath Source(const TCheckContext& c) {
        return c.Resolve(c.Tx.GetCreateColumnTable().GetCopyFromTable());
    }

    static void Resolve(TCheckContext& c) {
        const auto& request = c.Tx.GetCreateColumnTable();
        c.Parent = c.Resolve(c.Tx.GetWorkingDir());
        c.Target = c.Parent.Child(request.GetName());
        if (c.Parent.IsResolved() && c.Parent.IsUnderOperation()) { // it can be made by another part of the request
            c.Target = TPath::ResolveWithInactive(c.Id, c.Target.PathString(), c.Raw());
            c.Parent = c.Target.Parent();
        }
    }

    static std::optional<TRefusal> CheckRequest(const TCheckContext& c) {
        if (!AppData()->FeatureFlags.GetEnableColumnTablesBackup()) {
            return TRefusal{StatusPreconditionFailed,
                "Read-Only Copy Column Table is supported only for backups. Backups are disabled for the database."};
        }
        if (!c.Tx.GetCreateColumnTable().GetIsBackup()) {
            return TRefusal{StatusPreconditionFailed, "Read-Only Copy Column Table is supported for backup only."};
        }
        const auto source = Source(c);
        const auto checks = source.Check();
        checks
            .NotEmpty()
            .NotUnderDomainUpgrade()
            .IsAtLocalSchemeShard()
            .IsResolved()
            .NotDeleted()
            .NotBackupTable()
            .NotAsyncReplicaTable()
            .NotUnderTheSameOperation(c.Id.GetTxId())
            .NotUnderOperation()
            .IsColumnTable();
        return checks ? std::nullopt : std::make_optional(TRefusal::From(checks));
    }

    static void ParentRule(const TCheckContext& c, const TPath::TChecker& checks) {
        checks
            .NotEmpty()
            .NotUnderDomainUpgrade()
            .IsAtLocalSchemeShard()
            .IsResolved()
            .NotDeleted()
            .NotUnderDeleting()
            .FailOnRestrictedCreateInTempZone(c.Tx.GetAllowCreateInTempDir());
        if (checks && (c.Parent.IsUnderMoving() || c.Parent.IsUnderCreating())) {
            checks.IsUnderTheSameOperation(c.Id.GetTxId());
        } else {
            checks.NotUnderOperation();
        }
    }

    static void TargetRule(const TCheckContext& c, const TPath::TChecker& checks) {
        checks.IsAtLocalSchemeShard();
        if (!c.Target.IsResolved()) {
            checks
                .NotEmpty()
                .NotResolved();
        } else if (c.Target.IsUnderDeleting() || c.Target.IsUnderMoving()) { // the name becomes free
            checks.IsUnderTheSameOperation(c.Id.GetTxId());
        } else {
            checks
                .NotUnderTheSameOperation(c.Id.GetTxId())
                .FailOnExist(Desc.Target, !c.Tx.GetFailOnExist());
        }
        if (checks) {
            checks
                .DepthLimit()
                .IsValidLeafName(c.UserToken);
        }
    }

    static TChecked<TPath> Check(const TCheckContext& c) {
        const auto source = Source(c);
        if (TString error; !c.SS.CheckLocks(source->PathId, c.Tx, error)) {
            return TRefusal{StatusMultipleModifications, error};
        }
        return source;
    }

    static TPathId SourcePath(const TCheckContext&, const TPath& source) {
        return source->PathId;
    }

    static void NewPath(const TCheckContext&, TPath& source, TNewPath& path) {
        path.Shadow = true;
        path.UserAttrs = new TUserAttributes(1);
        path.UserAttrs->Attrs = source->UserAttrs->Attrs;
    }

    static void Apply(TApplyContext& c, TPath& source) {
        auto& path = c.Changes.EditPath(c.PathId());
        path.Owner = source->Owner;
        path.ACL = source->ACL;
        c.Changes.LockPath(source->PathId, TPathElement::EPathState::EPathStateCopying);

        const auto original = c.SS.ColumnTables.GetVerifiedPtr(source->PathId);
        auto table = std::make_shared<TColumnTableInfo>(*original);
        ++table->AlterVersion;
        table->IsReadOnly = true;
        table->Stats = {};
        c.SS.SetPartitioning(c.PathId(), table);
        c.Changes.Create(c.PathId(), table);
        AddTierReferences(c, *table);

        for (const ui64 tablet : original->GetShardIdsSet()) {
            UseTabletOfOther(c, c.SS.TabletIdToShardIdx.at(TTabletId(tablet)), TTxState::ConfigureParts);
        }
    }
};

} // namespace

DECL_REQUEST_NAME(ESchemeOpCreateColumnTable, CreateColumnTable)
DECL_PART_FACTORY(CreateNewColumnTable, TCreateColumnTable)
DECL_PART_FACTORY(CreateAlterColumnTable, TAlterColumnTable)
DECL_PART_FACTORY(CreateDropColumnTable, TDropColumnTable)
DECL_PART_FACTORY(CreateReadOnlyCopyColumnTable, TReadOnlyCopyColumnTable)

} // namespace NKikimr::NSchemeShard
