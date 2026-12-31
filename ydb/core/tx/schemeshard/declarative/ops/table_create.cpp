#include <ydb/core/tx/schemeshard/declarative/ops/table.h>

#include <ydb/core/base/kmeans_clusters.h>
#include <ydb/core/base/table_index.h>
#include <ydb/core/protos/datashard_config.pb.h>
#include <ydb/core/protos/generated_column.pb.h>
#include <ydb/core/scheme/scheme_tabledefs.h>

#include <util/generic/algorithm.h>
#include <util/generic/is_in.h>

namespace NKikimr::NSchemeShard {

namespace {

using namespace NDecl;
using enum NKikimrScheme::EStatus;

using TSchema = NKikimrSchemeOp::TTableDescription;

std::optional<TRefusal> CheckColumns(const TSchema& schema) {
    const auto& flags = AppData()->FeatureFlags;
    const THashSet<TString> keys(schema.GetKeyColumnNames().begin(), schema.GetKeyColumnNames().end());
    THashSet<TString> serial;
    for (const auto& column : schema.GetColumns()) {
        if (column.HasDefaultFromSequence()) {
            serial.insert(column.GetName());
        }
    }

    for (const auto& column : schema.GetColumns()) {
        const auto& name = column.GetName();
        const bool isKey = keys.contains(name);
        const auto& expression = column.GetDefaultFromExpression();
        if (column.HasDefaultFromExpression() && expression.GetStored() && !expression.GetWritable()) {
            for (const auto& source : expression.GetDependencyColumnNames()) {
                if (serial.contains(source)) {
                    return TRefusal{StatusPreconditionFailed, TStringBuilder() << "STORED generated column '" << name
                        << "' cannot depend on Serial column '" << source << "'"};
                }
            }
        }
        if (isKey && column.GetType() == "Uuid" && !flags.GetEnableUuidAsPrimaryKey()) {
            return TRefusal{StatusPreconditionFailed, "Uuid as primary key is forbiden by configuration: " + name};
        }
        if (column.GetNotNull() && isKey && !flags.GetEnableNotNullColumns()) {
            return TRefusal{StatusPreconditionFailed, "It is not allowed to create not null pk: " + name};
        }
        if (column.GetNotNull() && !isKey && !flags.GetEnableNotNullDataColumns()) {
            return TRefusal{StatusPreconditionFailed, "It is not allowed to create not null data column: " + name};
        }
    }
    return std::nullopt;
}

TChecked<TVector<TTableShardInfo>> MakePartitions(const TTableInfo& table, const TSchema& schema) {
    if (table.KeyColumnIds.empty()) {
        return TRefusal{StatusSchemeError, "No key columns specified"};
    }
    TVector<NScheme::TTypeInfo> types;
    for (const ui32 id : table.KeyColumnIds) {
        const auto& column = table.Columns.at(id);
        if (!IsAllowedKeyType(column.PType)) {
            return TRefusal{StatusSchemeError, TStringBuilder() << "Column " << column.Name
                << " has wrong key type " << NScheme::TypeName(column.PType)};
        }
        types.push_back(column.PType);
    }

    TVector<TString> rangeEnds;
    TString error;
    if (schema.HasUniformPartitionsCount()) {
        const ui32 count = schema.GetUniformPartitionsCount();
        if (count == 0) {
            return TRefusal{StatusSchemeError, "Invalid table partition count specified: 0"};
        }
        if (!TSchemeShard::FillUniformPartitioning(rangeEnds, types.size(), types[0], count, AppData()->TypeRegistry, error)) {
            return TRefusal{StatusSchemeError, error};
        }
    } else if (!TSchemeShard::FillSplitPartitioning(rangeEnds, types, schema.GetSplitBoundary(), error)) {
        return TRefusal{StatusSchemeError, error};
    }
    rangeEnds.emplace_back(); // the end of the last range is +INF

    TVector<TCell> previous(types.size()); // (NULL, NULL, .., NULL)
    TVector<TCell> key;
    for (ui32 i = 0; i < rangeEnds.size(); ++i) {
        Y_ENSURE(TSerializedCellVec::TryParseCells(rangeEnds[i], key));
        if (CompareBorders<true, true>(previous, key, true, true, types) >= 0) {
            return TRefusal{StatusSchemeError, TStringBuilder() << "Partition ranges are not sorted at index " << i};
        }
        previous.swap(key);
    }

    TVector<TTableShardInfo> partitions;
    for (auto& end : rangeEnds) {
        partitions.emplace_back(InvalidShardIdx, std::move(end));
    }
    return partitions;
}

// The only pool kind of the database. None, if the request says itself where the data goes.
std::optional<TString> DefaultPoolKind(const TStoragePools& pools, const NKikimrSchemeOp::TPartitionConfig& config) {
    if (pools.empty() || config.HasChannelProfileId()
        || AnyOf(config.GetColumnFamilies(), [](const auto& family) { return family.HasStorage(); })
        || AnyOf(pools, [&](const auto& pool) { return pool.GetKind() != pools.begin()->GetKind(); }))
    {
        return std::nullopt;
    }
    return pools.begin()->GetKind();
}

// The level table of an index that is created together with its base table starts with one empty cluster.
void FillInitialHnswCentroid(TStepContext& c, NKikimrTxDataShard::TFlatSchemeTransaction& tx) {
    const auto parent = c.Target.Parent();
    const auto* info = c.SS.Indexes.FindPtr(parent->PathId);
    if (c.Target->Name != NTableIndex::NKMeans::LevelTable || !info
        || parent->CreateTxId != c.Id.GetTxId() || parent.Parent()->CreateTxId != c.Id.GetTxId())
    {
        return;
    }
    const auto& index = (*info)->AlterData ? *(*info)->AlterData : **info;
    if (index.Type != NKikimrSchemeOp::EIndexTypeGlobalHnsw || index.IndexKeys.size() != 1) {
        return;
    }
    const auto& hnsw = std::get<NKikimrSchemeOp::THnswIndexDescription>(index.SpecializedIndexDescription);
    TString error;
    const auto clusters = NKikimr::NKMeans::CreateClusters(
        NKikimr::NKMeans::MakeDistanceSettings(hnsw.GetSettings().settings()), 0, error);
    Y_ENSURE(clusters, error);
    tx.SetInitialHnswCentroid(clusters->GetEmptyRow());
}

struct TCreateAtShards {
    static void Fill(TStepContext& c, NKikimrTxDataShard::TFlatSchemeTransaction& tx) {
        c.SS.FillAsyncIndexInfo(c.PathId(), tx);
        FillInitialHnswCentroid(c, tx);
    }

    static void FillShard(TStepContext& c, const TTxState::TShardOperation& shard, NKikimrTxDataShard::TFlatSchemeTransaction& tx) {
        const auto position = c.SS.Tables.at(c.PathId())->GetPartitionStore().at(shard.Idx).Position;
        c.SS.FillTableDescription(c.PathId(), position, NEW_TABLE_ALTER_VERSION, tx.MutableCreateTable());
    }

    static void FillEvent(TStepContext& c, TEvDataShard::TEvProposeTransaction& event) {
        if (const ui64 domain = c.SS.ResolvePathIdForDomain(c.PathId()).LocalPathId) {
            event.Record.SetSubDomainPathId(domain);
        }
    }
};

struct TNewTable {
    TTableInfo::TPtr Table;
    TVector<TTableShardInfo> Partitions;
    TChannelsBindings Channels;
    std::optional<NKikimrSchemeOp::TPartitionConfig> ShardConfig;
    TUserAttributes::TPtr UserAttrs;
};

struct TCreateTable {
    static constexpr TPartDesc Desc{
        .Name = "TCreateTable",
        .Type = TTxState::TxCreateTable,
        .Kind = EKind::Create,
        .Target = NKikimrSchemeOp::EPathTypeTable,
    };
    using TObject = TTableInfo;
    using TSteps = TChain<
        NStep::TCreateShards,
        NStep::TProposeToDataShards<TCreateAtShards>,
        NStep::TPlan<NStep::EPlan::WithShards>,
        NStep::TWaitShards,
        NStep::TDone>;

    struct TOptions {
        THashSet<TString> LocalSequences;
        bool AllowPg = false;
        bool AllowShadowData = false;
    };

    static constexpr auto CountsChildren = NRowTable::CountsChildren;

    static TString Name(const TTxTransaction& tx) {
        return tx.GetCreateTable().GetName();
    }

    static std::optional<TRefusal> CheckRequest(const TCheckContext&) {
        if (AppData()->DataShardConfig.GetDisabledOnSchemeShard()) {
            return TRefusal{StatusPreconditionFailed, "OLTP schema operations are not supported"};
        }
        return std::nullopt;
    }

    static void ParentRule(const TCheckContext& c, const TPath::TChecker& checks) {
        checks
            .NotUnderDomainUpgrade()
            .IsAtLocalSchemeShard()
            .IsResolved()
            .NotDeleted()
            .NotUnderDeleting()
            .FailOnRestrictedCreateInTempZone(c.Tx.GetAllowCreateInTempDir());
        if (!checks) {
            return;
        }
        if (c.Parent->IsTableIndex()) {
            checks.IsInsideTableIndexPath();
            // An index build creates its tables many times, other tables come only together with the index.
            if (!NTableIndex::IsBuildImplTable(Name(c.Tx)) && !c.Tx.GetInternal()) {
                checks
                    .IsUnderCreating(StatusNameConflict)
                    .IsUnderTheSameOperation(c.Id.GetTxId());
            }
        } else if (!c.Tx.GetAllowAccessToPrivatePaths()) {
            checks
                .IsCommonSensePath()
                .IsLikeDirectory();
        }
    }

    // The common rule without DepthLimit for a table of an index.
    static void TargetRule(const TCheckContext& c, const TPath::TChecker& checks) {
        checks.IsAtLocalSchemeShard();
        if (c.Target.IsResolved()) {
            checks
                .NotUnderDeleting()
                .FailOnExist(Desc.Target, !c.Tx.GetFailOnExist());
        } else {
            checks
                .NotEmpty()
                .NotResolved();
        }
        if (!checks) {
            return;
        }
        if (!c.Parent->IsTableIndex()) {
            checks.DepthLimit();
        }
        checks
            .IsValidLeafName(c.UserToken)
            .PathsLimit()
            .DirChildrenLimit()
            .IsValidACL(c.Tx.GetModifyACL().GetDiffACL());
        if (!c.Tx.GetInternal()) {
            const auto shards = TTableInfo::ShardsToCreate(c.Tx.GetCreateTable());
            checks
                .ShardsLimit(shards)
                .PathShardsLimit(shards);
        }
    }

    // Columns of an index with a PostgreSQL type are allowed only if they come from the key of the base table.
    static std::optional<TRefusal> CheckIndexPg(const TCheckContext& c, const TTableInfo::TAlterTableInfo& table) {
        const auto& info = *c.SS.Indexes.at(c.Parent->PathId);
        const auto& index = info.AlterData ? *info.AlterData : info;
        const auto& base = *c.SS.Tables.at(c.Parent.Parent()->PathId);
        for (const auto& [_, column] : table.Columns) {
            if (column.PType.GetTypeId() != NScheme::NTypeIds::Pg) {
                continue;
            }
            const bool inherited = AnyOf(base.KeyColumnIds, [&](ui32 id) {
                const auto& key = base.Columns.at(id);
                return key.Name == column.Name && key.PType == column.PType && key.PTypeMod == column.PTypeMod;
            });
            if (!inherited || IsIn(index.IndexKeys, column.Name) || IsIn(index.IndexDataColumns, column.Name)) {
                return TRefusal{StatusSchemeError, TStringBuilder()
                    << "PostgreSQL compatibility is disabled for index column '" << column.Name << "'"};
            }
        }
        return std::nullopt;
    }

    static std::optional<TRefusal> CheckDomain(const TCheckContext& c) {
        const auto domain = c.Parent.DomainInfo();
        if (domain->IsSupportTransactions() || (domain->GetAlter() && domain->GetAlter()->IsSupportTransactions())) {
            return std::nullopt;
        }
        return TRefusal{StatusNameConflict, "Inclusive subDomain do not support shared transactions"};
    }

    // Fills the partition config of the schema with defaults.
    static std::optional<TRefusal> CompileConfig(const TCheckContext& c, const TOptions& options, TSchema& schema) {
        const bool physicalFilters = !AppData()->FeatureFlags.GetEnableLocalIndexAsSchemeObject();
        if (physicalFilters) {
            for (const auto& prefix : schema.GetPartitionConfig().GetByKeyFilterPrefixes()) {
                if (prefix.GetPrefixLength() > schema.KeyColumnNamesSize()) {
                    return TRefusal{StatusInvalidParameter, TStringBuilder() << "Invalid bloom filter prefix length "
                        << prefix.GetPrefixLength() << " for primary key with " << schema.KeyColumnNamesSize() << " columns"};
                }
            }
        }

        const auto poolKind = DefaultPoolKind(c.Parent.DomainInfo()->EffectiveStoragePools(), schema.GetPartitionConfig());
        const bool serverless = c.SS.IsServerlessDomain(c.Resolve(c.SS.RootPathId()));
        const bool shadowData = options.AllowShadowData || AppData()->AllowShadowDataInSchemeShardForTests;
        NKikimrSchemeOp::TPartitionConfig config;
        TString error;
        if (!TPartitionConfigMerger::ApplyChanges(config, TPartitionConfigMerger::DefaultConfig(AppData(), poolKind),
                schema.GetPartitionConfig(), schema.GetColumns(), AppData(), serverless, error, physicalFilters)
            || !TPartitionConfigMerger::VerifyCreateParams(config, AppData(), shadowData, error))
        {
            return TRefusal{StatusInvalidParameter, error};
        }
        if (!config.GetPartitioningPolicy().HasMinPartitionsCount()) {
            config.MutablePartitioningPolicy()->SetMinPartitionsCount(TTableInfo::ShardsToCreate(schema));
        }
        *schema.MutablePartitionConfig() = std::move(config);
        return std::nullopt;
    }

    static std::optional<TRefusal> BindChannels(const TCheckContext& c, TNewTable& result) {
        auto* ss = c.Raw();
        const auto domainId = c.Target.GetPathIdForDomain();
        TString error;
        if (ss->IsStorageConfigLogic(result.Table)) {
            TVector<TStorageRoom> rooms;
            rooms.emplace_back(0);
            THashMap<ui32, ui32> familyRooms;
            if (!ss->GetBindingsRooms(domainId, result.Table->PartitionConfig(), rooms, familyRooms, result.Channels, error)) {
                return TRefusal{StatusInvalidParameter,
                    "database doesn't have required storage pools to create tablet with storage config, details: " + error};
            }
            result.Table->SetRoom(rooms[0]);
            auto& config = result.ShardConfig.emplace();
            for (const auto& room : rooms) {
                config.AddStorageRooms()->CopyFrom(room);
            }
            for (const auto& [family, room] : familyRooms) {
                auto& item = *config.AddColumnFamilies();
                item.SetId(family);
                item.SetRoom(room);
            }
        } else if (ss->IsCompatibleChannelProfileLogic(domainId, result.Table)
            && !ss->GetChannelsBindings(domainId, result.Table, result.Channels, error))
        {
            return TRefusal{StatusInvalidParameter, error};
        }
        return std::nullopt;
    }

    static TChecked<TNewTable> Check(const TCheckContext& c, const TOptions& options) {
        const auto& flags = AppData()->FeatureFlags;
        const bool inIndex = c.Parent->IsTableIndex();

        auto schema = c.Tx.GetCreateTable();
        if (c.Tx.GetWorkingDir().StartsWith(JoinPath({c.Parent.GetDomainPathString(), ".backups/collections"}))) {
            schema.SetSystemColumnNamesAllowed(true);
        }
        if (schema.GetIsBackup()) {
            return TRefusal{StatusInvalidParameter, "Cannot create table with explicit 'IsBackup' property"};
        }
        if (auto refusal = NRowTable::CheckDetailedMetrics(schema, true)) {
            return *refusal;
        }
        if (inIndex && schema.HasTTLSettings()) {
            return TRefusal{StatusInvalidParameter, "TTL on index table is not supported"};
        }
        if (auto refusal = CheckDomain(c)) {
            return *refusal;
        }

        // SchemeShard gives the ids, not the user.
        for (auto& column : *schema.MutableColumns()) {
            column.ClearId();
        }
        schema.ClearKeyColumnIds();
        if (auto refusal = CheckColumns(schema)) {
            return *refusal;
        }
        const bool tiering = schema.GetPartitionConfig().HasTieringPolicy();
        if (auto refusal = CompileConfig(c, options, schema)) {
            return *refusal;
        }

        const bool disablePg = flags.GetDisablePgCompatibility() && !options.AllowPg;
        const bool checkIndexPg = disablePg && inIndex && (c.Tx.GetInternal()
            || (c.IsAllowedPrivateTables && c.Tx.GetOperationType() == NKikimrSchemeOp::ESchemeOpInitiateBuildIndexImplTable));
        const auto domain = c.Parent.DomainInfo();
        TString error;
        const auto columns = TTableInfo::CreateAlterData(nullptr, schema, *AppData()->TypeRegistry, domain->GetSchemeLimits(), *domain,
            NRowTable::SchemaFeatures(disablePg && !checkIndexPg), error, options.LocalSequences, false, tiering);
        if (!columns) {
            return TRefusal{StatusSchemeError, error};
        }
        if (checkIndexPg) {
            if (auto refusal = CheckIndexPg(c, *columns)) {
                return *refusal;
            }
        }

        TNewTable result{.Table = new TTableInfo(std::move(*columns))};
        result.Table->PartitionsInShardIdxFormat = flags.GetEnableTablePartitionsFormatShardIdx()
            && flags.GetEnableTablePartitionsFormatShardIdxByDefault();
        auto partitions = MakePartitions(*result.Table, schema);
        if (const auto* refusal = std::get_if<TRefusal>(&partitions)) {
            return *refusal;
        }
        result.Partitions = std::move(std::get<0>(partitions));
        if (auto refusal = BindChannels(c, result)) {
            return *refusal;
        }

        result.UserAttrs = new TUserAttributes(1);
        if (!result.UserAttrs->ApplyPatch(EUserAttributesOp::CreateTable, c.Tx.GetAlterUserAttributes(), error)
            || !result.UserAttrs->CheckLimits(error))
        {
            return TRefusal{StatusInvalidParameter, error};
        }
        return result;
    }

    static void NewPath(const TCheckContext&, TNewTable& table, TNewPath& path) {
        path.UserAttrs = table.UserAttrs;
    }

    static void Apply(TApplyContext& c, TNewTable& data) {
        const auto& table = data.Table;
        const auto shard = TShardInfo::DataShardInfo(c.Id.GetTxId(), c.PathId()).WithBindedChannels(data.Channels);
        for (auto& partition : data.Partitions) {
            partition.ShardIdx = c.Changes.CreateShard(*c.TxState, TShardInfo(shard));
            if (data.ShardConfig) {
                table->PerShardPartitionConfig[partition.ShardIdx] = *data.ShardConfig;
            }
        }
        c.Changes.Create(c.PathId(), table);
        c.SS.SetPartitioning(c.PathId(), table, std::move(data.Partitions));
        c.Changes.Rows([table](TSchemeShard& ss, NIceDb::TNiceDb& db) {
            for (const auto& [idx, config] : table->PerShardPartitionConfig) {
                ss.PersistAddTableShardPartitionConfig(db, idx, config);
            }
        });
        c.Changes.AddGauge(table->PartitionsInShardIdxFormat ? COUNTER_FORMAT_SHARDIDX_TABLE_COUNT : COUNTER_FORMAT_POSITION_TABLE_COUNT, 1);

        auto& path = c.Changes.EditPath(c.PathId());
        path.SetAsyncReplica(table->IsAsyncReplica());
        if (table->IsIncrementalRestoreTable()) {
            path.SetIncrementalRestoreTable();
        }
    }

    static void OnPlan(TStepContext& c) {
        const auto table = c.SS.Tables.at(c.PathId());
        c.Changes.Edit<TTableInfo>(c.PathId()).AlterVersion = NEW_TABLE_ALTER_VERSION;
        c.Changes.Rows([id = c.PathId()](TSchemeShard& ss, NIceDb::TNiceDb& db) { ss.PersistTableCreated(db, id); });
        NRowTable::SyncTtl(c, table);
    }
};

using TCreateTablePart = TDeclared<TCreateTable>;

} // namespace

namespace NOperation {

using TCreateTableTag = TSchemeTxTraits<NKikimrSchemeOp::EOperationType::ESchemeOpCreateTable>;

template <>
std::optional<TString> GetTargetName<TCreateTableTag>(TCreateTableTag, const TTxTransaction& tx) {
    const auto& create = tx.GetCreateTable();
    return create.HasCopyFromTable() ? std::nullopt : std::make_optional(create.GetName());
}

template <>
bool SetName<TCreateTableTag>(TCreateTableTag, TTxTransaction& tx, const TString& name) {
    tx.MutableCreateTable()->SetName(name);
    return true;
}

} // namespace NOperation

ISubOperation::TPtr CreateNewTable(TOperationId id, const TTxTransaction& tx, const THashSet<TString>& localSequences, bool allowPgForBackup) {
    return MakeSubOperation<TCreateTablePart>(id, tx, TCreateTable::TOptions{.LocalSequences = localSequences, .AllowPg = allowPgForBackup});
}

ISubOperation::TPtr CreateNewTable(TOperationId id, TTxState::ETxState state) {
    return MakeSubOperation<TCreateTablePart>(id, state);
}

ISubOperation::TPtr CreateInitializeBuildIndexImplTable(TOperationId id, const TTxTransaction& tx, const THashSet<TString>& localSequences) {
    return MakeSubOperation<TCreateTablePart>(id, tx, TCreateTable::TOptions{.LocalSequences = localSequences, .AllowShadowData = true});
}

ISubOperation::TPtr CreateInitializeBuildIndexImplTable(TOperationId id, TTxState::ETxState state) {
    return CreateNewTable(id, state);
}

} // namespace NKikimr::NSchemeShard
