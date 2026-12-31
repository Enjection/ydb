#include <ydb/core/tx/schemeshard/declarative/ops/table.h>
#include <ydb/core/tx/schemeshard/index/index_utils.h>

#include <ydb/core/base/table_index.h>
#include <ydb/core/protos/generated_column.pb.h>

#include <util/generic/is_in.h>

namespace NKikimr::NSchemeShard {

namespace NDecl::NRowTable {

namespace {

THashSet<TString> NotNullColumns(const TTableIndexInfo& index, const TTableInfo& table) {
    const auto* fulltext = std::get_if<NKikimrSchemeOp::TFulltextIndexDescription>(&index.SpecializedIndexDescription);
    if (fulltext && fulltext->GetUseRowIdAsDocId()) {
        return {NTableIndex::NFulltext::RowIdColumn};
    }
    THashSet<TString> columns;
    if (NTableIndex::IsCompactFulltextIndex(index.Type)
        || index.Type == NKikimrSchemeOp::EIndexTypeGlobalFulltextPlain
        || index.Type == NKikimrSchemeOp::EIndexTypeGlobalFulltextRelevance
        || index.Type == NKikimrSchemeOp::EIndexTypeGlobalJson)
    {
        for (const ui32 id : table.KeyColumnIds) {
            columns.insert(table.Columns.at(id).Name);
        }
    }
    return columns;
}

} // namespace

std::optional<TRefusal> CheckIndexNotNull(const TSchemeShard& ss, const TPath& index, const NKikimrSchemeOp::TTableDescription& alter) {
    using enum NKikimrScheme::EStatus;
    if (!AnyOf(alter.GetColumns(), DropsNotNull)) {
        return std::nullopt;
    }
    const auto* info = ss.Indexes.FindPtr(index->PathId);
    if (!info) {
        return TRefusal{StatusPreconditionFailed, "Index metadata is missing for path: " + index.PathString()};
    }
    const auto table = index.Parent();
    const auto* tableInfo = ss.Tables.FindPtr(table->PathId);
    if (!tableInfo) {
        return TRefusal{StatusPreconditionFailed, "Table metadata is missing for path: " + table.PathString()};
    }
    const auto required = NotNullColumns(**info, **tableInfo);
    for (const auto& column : alter.GetColumns()) {
        if (DropsNotNull(column) && required.contains(column.GetName())) {
            return TRefusal{StatusPreconditionFailed, TStringBuilder() << "Cannot drop NOT NULL on column '" << column.GetName()
                << "': index '" << index.LeafName() << "' requires a non-null document id"};
        }
    }
    return std::nullopt;
}

} // namespace NDecl::NRowTable

namespace {

using namespace NDecl;
using enum NKikimrScheme::EStatus;

using TSchema = NKikimrSchemeOp::TTableDescription;
using TReplication = NKikimrSchemeOp::TTableReplicationConfig;

bool IsVirtual(const NKikimrSchemeOp::TColumnDescription& column) {
    const auto& expression = column.GetDefaultFromExpression();
    return column.HasDefaultFromExpression() && !expression.GetStored() && !expression.GetWritable();
}

bool HasColumn(const TTableInfo& table, const TString& name) {
    return table.GetColumnIdByNameSlow(name) != TTableInfo::InvalidColumnId;
}

struct TAlterAtShards {
    static TString Body(TStepContext& c, const TShardIdx& shard, TMessageSeqNo seqNo) {
        return c.SS.FillAlterTableTxBody(c.PathId(), shard, seqNo);
    }
};

struct TNewSchema {
    TTableInfo::TAlterDataPtr Alter;
    TBindingsRoomsChanges Rooms;
};

struct TAlterTable {
    static constexpr TPartDesc Desc{
        .Name = "TAlterTable",
        .Type = TTxState::TxAlterTable,
        .Kind = EKind::Alter,
        .Target = NKikimrSchemeOp::EPathTypeTable,
    };
    using TObject = TTableInfo;
    using TSteps = TChain<
        NStep::TCreateShards,
        NStep::TProposeToDataShards<TAlterAtShards>,
        NStep::TPlan<NStep::EPlan::WithShards>,
        NStep::TWaitShards,
        NStep::TDone>;

    struct TOptions {
        bool AllowShadowData = false;
    };

    // Request and path.

    static TPathId RequestedId(const TCheckContext& c) {
        const auto& alter = c.Tx.GetAlterTable();
        return alter.HasPathId() ? TPathId::FromProto(alter.GetPathId())
            : alter.HasId_Deprecated() ? c.SS.MakeLocalId(alter.GetId_Deprecated())
            : InvalidPathId;
    }

    static std::optional<TRefusal> CheckApplyIf(const TCheckContext& c) {
        if (TString error; !c.Raw()->CheckApplyIf(c.Tx, error)) {
            return TRefusal{StatusPreconditionFailed, error};
        }
        return std::nullopt;
    }

    static std::optional<TRefusal> CheckRequest(const TCheckContext& c) {
        const auto& alter = c.Tx.GetAlterTable();
        const auto id = RequestedId(c);
        if (!alter.HasName() && !id) {
            return TRefusal{StatusInvalidParameter, "No table name or pathId in Alter"};
        }
        // The version guard answers even if the table has been dropped since.
        return id && AnyOf(alter.GetColumns(), IsVirtual) ? CheckApplyIf(c) : std::nullopt;
    }

    static void Resolve(TCheckContext& c) {
        const auto id = RequestedId(c);
        c.Target = id ? c.Resolve(id) : c.Resolve(c.Tx.GetWorkingDir()).Dive(c.Tx.GetAlterTable().GetName());
        if (c.Target.IsResolved() && !c.Target->IsRoot()) {
            c.Parent = c.Target.Parent();
        }
    }

    // Tables of an index are altered only together with the index. Two internal changes do not touch
    // the layout and come alone: the replication config and the repair of shadow data.
    static bool MayAlterIndexTable(const TCheckContext& c) {
        return c.IsAllowedPrivateTables || (c.Tx.GetInternal()
            && (c.Tx.GetOperationType() == NKikimrSchemeOp::ESchemeOpRepairIndexShadowData
                || NRowTable::HasOnlyFields(c.Tx.GetAlterTable(), {"PathId", "ReplicationConfig"})));
    }

    static void TargetRule(const TCheckContext& c, const TPath::TChecker& checks) {
        checks
            .NotEmpty()
            .NotUnderDomainUpgrade()
            .IsAtLocalSchemeShard()
            .IsResolved()
            .NotDeleted()
            .IsTable()
            .NotUnderOperation();
        if (checks && !c.Tx.GetInternal()) {
            checks
                .NotAsyncReplicaTable()
                .NotBackupTable();
        }
        if (!MayAlterIndexTable(c)) {
            checks.IsCommonSensePath();
        }
    }

    // State of the table and of its neighbours.

    static std::optional<TRefusal> CheckSequences(const TCheckContext& c, THashSet<TString>& sequences) {
        for (const auto& column : c.Tx.GetAlterTable().GetColumns()) {
            if (!column.HasDefaultFromSequence()) {
                continue;
            }
            const auto& name = column.GetDefaultFromSequence(); // a full path, or a name inside the table
            const auto sequence = name.StartsWith('/') ? c.Resolve(name) : c.Target.Child(name);
            const auto checks = sequence.Check();
            checks
                .NotEmpty()
                .NotUnderDomainUpgrade()
                .IsAtLocalSchemeShard()
                .IsResolved()
                .NotDeleted()
                .IsSequence()
                .NotUnderDeleting()
                .NotUnderOperation();
            if (!checks) {
                return TRefusal::From(checks);
            }
            sequences.insert(name);
        }
        return std::nullopt;
    }

    static std::optional<TRefusal> CheckState(const TCheckContext& c, const TTableInfo& table) {
        if (TString error; !c.SS.CheckLocks(c.Target->PathId, c.Tx, error)) {
            return TRefusal{StatusMultipleModifications, error};
        }
        if (c.SS.IsTableInBackupCollection(c.Target->PathId)) {
            return TRefusal{StatusPreconditionFailed,
                "Alter schema forbidden: table is part of a backup collection. Remove it from collection first."};
        }
        if (table.AlterVersion == 0) {
            return TRefusal{StatusMultipleModifications, "Table is not created yet"};
        }
        if (table.AlterData) {
            return TRefusal{StatusMultipleModifications, "There's another Alter in flight"};
        }
        for (const auto& index : NRowTable::LiveIndexes(c.Target)) {
            if (auto refusal = NRowTable::CheckIndexNotNull(c.SS, index, c.Tx.GetAlterTable())) {
                return refusal;
            }
        }
        return std::nullopt;
    }

    static std::optional<TRefusal> CheckActivatedStream(const TCheckContext& c, const TPathId& id) {
        const auto path = c.Resolve(id);
        const auto checks = path.Check();
        checks
            .NotEmpty()
            .IsResolved()
            .IsAtLocalSchemeShard()
            .NotDeleted()
            .IsCdcStream()
            .NotUnderOperation();
        if (!checks || path->ParentPathId != c.Target->PathId) {
            return TRefusal{StatusPreconditionFailed, "CDC activation targets must be distinct live streams of the replica table"};
        }

        const auto& stream = *c.SS.CdcStreams.at(id);
        if (stream.AlterData || stream.State != NKikimrSchemeOp::ECdcStreamStateDisabled
            || stream.ResolvedTimestamps || stream.VirtualTimestamps || stream.SchemaChanges
            || !IsIn({NKikimrSchemeOp::ECdcStreamFormatJson, NKikimrSchemeOp::ECdcStreamFormatDynamoDBStreamsJson,
                NKikimrSchemeOp::ECdcStreamFormatDebeziumJson}, stream.Format))
        {
            return TRefusal{StatusPreconditionFailed, "CDC activation supports Disabled JSON streams without timestamps or schema changes"};
        }

        const auto topicPath = path.Child("streamImpl");
        const auto topicChecks = topicPath.Check();
        topicChecks
            .NotEmpty()
            .IsResolved()
            .NotDeleted()
            .IsPQGroup()
            .NotUnderOperation();
        if (!topicChecks) {
            return TRefusal{StatusPreconditionFailed, "CDC activation requires an idle managed stream topic"};
        }
        const auto topic = c.SS.Topics.at(topicPath->PathId);
        const auto config = topic->GetTabletConfig();
        if (topic->AlterData || config.GetReplicationSourceConsumer().empty() || config.GetPartitionConfig().HasMirrorFrom()) {
            return TRefusal{StatusPreconditionFailed, "CDC activation requires a managed stream topic with mirroring stopped"};
        }
        return std::nullopt;
    }

    static std::optional<TRefusal> CheckActivation(const TCheckContext& c, const TReplication& config) {
        const auto& alter = c.Tx.GetAlterTable();
        if (alter.ActivateCdcStreamsSize() == 0) {
            return std::nullopt;
        }
        if (!AppData()->FeatureFlags.GetEnableCdcHandoff()) {
            return TRefusal{StatusPreconditionFailed, "CDC handoff is disabled on the destination SchemeShard (EnableCdcHandoff)"};
        }
        if (!c.Tx.GetInternal() || !c.Tx.HasExpectedReplicationOwnerPathId() || !c.Target.IsCommonSensePath()
            || !NRowTable::HasOnlyFields(alter, {"Name", "PathId", "ActivateCdcStreams"}))
        {
            return TRefusal{StatusPreconditionFailed,
                "CDC activation requires an internal owner-checked request with only the table path and stream IDs"};
        }
        const auto owner = TPathId::FromProto(c.Tx.GetExpectedReplicationOwnerPathId());
        if (!owner.OwnerId || !owner.LocalPathId
            || !config.HasOwnerPathId() || TPathId::FromProto(config.GetOwnerPathId()) != owner
            || config.GetMode() != TReplication::REPLICATION_MODE_READ_ONLY
            || config.GetConsistencyLevel() != TReplication::CONSISTENCY_LEVEL_ROW
            || IsIn({TReplication::WAITING_IMPORT, TReplication::IMPORTING}, config.GetImportState()))
        {
            return TRefusal{StatusPreconditionFailed, "CDC activation requires the exact owner of a read-only ROW replica"};
        }

        THashSet<TPathId> seen;
        for (const auto& proto : alter.GetActivateCdcStreams()) {
            const auto id = TPathId::FromProto(proto);
            if (!seen.insert(id).second) {
                return TRefusal{StatusPreconditionFailed, "CDC activation targets must be distinct live streams of the replica table"};
            }
            if (auto refusal = CheckActivatedStream(c, id)) {
                return refusal;
            }
        }
        return std::nullopt;
    }

    static std::optional<TRefusal> CheckOwner(const TCheckContext& c, const TReplication& config) {
        const auto& alter = c.Tx.GetAlterTable();
        if (!alter.HasReplicationConfig()) {
            return std::nullopt;
        }
        const auto ownerOf = [](const TReplication& one) {
            return one.HasOwnerPathId() ? TPathId::FromProto(one.GetOwnerPathId()) : TPathId();
        };
        const auto owner = ownerOf(config);
        const auto next = ownerOf(alter.GetReplicationConfig());
        if (owner && owner != next && !c.Tx.HasExpectedReplicationOwnerPathId()) {
            // A replication that is being dropped still owns its tables.
            const auto* path = c.SS.PathsById.FindPtr(owner);
            if (!next || !c.SS.IsLocalId(owner) || (path && !(*path)->Dropped())) {
                return TRefusal{StatusPreconditionFailed, "Table is owned by another replication"};
            }
        }
        if (next && config.GetMode() == TReplication::REPLICATION_MODE_READ_ONLY && !config.HasOwnerPathId()) {
            return TRefusal{StatusPreconditionFailed, "Cannot attach a replication to a table that is already read-only"};
        }
        return std::nullopt;
    }

    // The new schema.

    static std::optional<TRefusal> CheckIndexTable(const TCheckContext& c, const TTableInfo& table) {
        const auto& alter = c.Tx.GetAlterTable();
        const bool onlyDropsNotNull = c.Tx.GetInternal() && AllOf(alter.GetColumns(), [&](const auto& column) {
            return NRowTable::HasOnlyFields(column, {"Name", "NotNull"}) && NRowTable::DropsNotNull(column)
                && HasColumn(table, column.GetName());
        });
        if ((alter.ColumnsSize() && !onlyDropsNotNull) || alter.DropColumnsSize()) {
            return TRefusal{StatusInvalidParameter, "Adding or dropping columns in index table is not supported"};
        }
        if (alter.ColumnsSize() && c.Target.IsInsideTableIndexPath()) {
            if (auto refusal = NRowTable::CheckIndexNotNull(c.SS, c.Target.Parent(), alter)) {
                return refusal;
            }
        }
        if (alter.HasTTLSettings()) {
            return TRefusal{StatusInvalidParameter, "TTL on index table is not supported"};
        }
        return std::nullopt;
    }

    static std::optional<TRefusal> CheckOptions(const TTableInfo& table, const TSchema& alter) {
        const bool columns = alter.ColumnsSize() || alter.DropColumnsSize();
        if (alter.HasIsBackup() && alter.GetIsBackup() != table.IsBackup) {
            return TRefusal{StatusInvalidParameter, "Cannot add/remove 'IsBackup' property"};
        }
        if (alter.HasIsRestore() && alter.GetIsRestore() != table.IsRestore) {
            return TRefusal{StatusInvalidParameter, "Cannot add/remove 'IsRestore' property"};
        }
        if (!columns && !alter.HasPartitionConfig() && !alter.HasTTLSettings() && !alter.HasReplicationConfig()
            && !alter.HasIncrementalBackupConfig() && !alter.HasDetailedMetricsSettings()
            && !alter.MultiColumnStatisticsSize() && !alter.DropMultiColumnStatisticsSize())
        {
            return TRefusal{StatusInvalidParameter, "No changes specified"};
        }
        if (columns && alter.GetPartitionConfig().HasFreezeState()) {
            return TRefusal{StatusInvalidParameter, "Mix freeze cmd with other options is forbidden"};
        }
        return NRowTable::CheckDetailedMetrics(alter, false);
    }

    static std::optional<TRefusal> CheckColumns(const TCheckContext& c, const TTableInfo& table, const TSchema& alter) {
        for (const auto& column : alter.GetColumns()) {
            if (column.HasDefaultFromLiteral() && !c.SS.EnableAddColumsWithDefaults) {
                return TRefusal{StatusInvalidParameter, "Adding columns with defaults is disabled"};
            }
            // The rows that are there need a value. For an old column the data is validated separately.
            if (column.GetNotNull() && !column.HasDefaultFromLiteral() && !column.HasDefaultFromSequence()
                && !IsVirtual(column) && !HasColumn(table, column.GetName()))
            {
                return TRefusal{StatusInvalidParameter, "Not null columns without defaults are not supported."};
            }
        }
        if (AnyOf(alter.GetDropColumns(), [](const auto& column) { return column.GetName().empty(); })) {
            return TRefusal{StatusInvalidParameter, "Must specify name for the column to drop"};
        }
        return std::nullopt;
    }

    static std::optional<TRefusal> CheckFreeze(const TTableInfo& table, const TSchema& alter) {
        if (!alter.GetPartitionConfig().HasFreezeState()) {
            return std::nullopt;
        }
        const auto& old = table.PartitionConfig();
        const auto state = old.HasFreezeState() ? old.GetFreezeState() : NKikimrSchemeOp::EFreezeState::Unfreeze;
        if (state == alter.GetPartitionConfig().GetFreezeState()) {
            return TRefusal{StatusAlreadyExists, "Requested freeze state already set"};
        }
        return std::nullopt;
    }

    static std::optional<TRefusal> CheckTtlOfIndexes(const TCheckContext& c, const TSchema& alter) {
        if (!IsDeleteTtlEnabled(alter.GetTTLSettings())) {
            return std::nullopt;
        }
        for (const auto& path : NRowTable::LiveIndexes(c.Target)) {
            const auto* index = c.SS.Indexes.FindPtr(path->PathId);
            if (index && !DoesIndexSupportTTL((*index)->Type)) {
                return TRefusal{StatusInvalidParameter, TStringBuilder() << "Table with " << (*index)->Type << " index doesn't support TTL"};
            }
        }
        return std::nullopt;
    }

    // Only trusted code may set NOT NULL: SchemeShard does not look at the data here.
    static std::optional<TRefusal> CheckInternalFields(const TTableInfo& table, const TSchema& alter) {
        const auto refuse = [](const char* field, const TString& column) {
            return TRefusal{StatusInvalidParameter, TStringBuilder() << "Cannot set " << field << " on column '" << column
                << "' in a ModifyScheme request — Internal flag is not set. "
                "To override, set Internal = true. This is dangerous: only do this if you know what you are doing"};
        };
        for (const auto& column : alter.GetColumns()) {
            if (column.GetNotNull() && !(IsVirtual(column) && !HasColumn(table, column.GetName()))) {
                return refuse("NotNull to true", column.GetName());
            }
            if (column.HasSetNotNullInProgress()) {
                return refuse("NotNullInProgress", column.GetName());
            }
        }
        return std::nullopt;
    }

    static TChecked<TTableInfo::TAlterDataPtr> MakeSchema(const TCheckContext& c, const TOptions& options,
        const TTableInfo::TPtr& table, const THashSet<TString>& sequences)
    {
        auto alter = c.Tx.GetAlterTable();
        if (alter.ActivateCdcStreamsSize()) {
            // The sender leaves the config out: an older SchemeShard then sees an empty alter.
            alter.MutableReplicationConfig()->SetMode(TReplication::REPLICATION_MODE_NONE);
        }

        std::optional<TRefusal> refusal;
        if ((!c.Target.IsCommonSensePath() && (refusal = CheckIndexTable(c, *table)))
            || (refusal = CheckOptions(*table, alter))
            || (refusal = CheckColumns(c, *table, alter))
            || (refusal = CheckFreeze(*table, alter))
            || (refusal = CheckTtlOfIndexes(c, alter)))
        {
            return *refusal;
        }

        // SchemeShard gives the ids, not the user.
        for (auto& column : *alter.MutableColumns()) {
            column.ClearId();
        }
        for (auto& column : *alter.MutableDropColumns()) {
            column.ClearId();
        }

        const auto* appData = AppData();
        const auto& old = table->PartitionConfig();
        const bool tiering = alter.GetPartitionConfig().HasTieringPolicy();
        const bool serverless = c.SS.IsServerlessDomain(c.Resolve(c.SS.RootPathId()));
        const bool shadowData = options.AllowShadowData || appData->AllowShadowDataInSchemeShardForTests;
        NKikimrSchemeOp::TPartitionConfig config;
        TString error;
        if (!TPartitionConfigMerger::ApplyChanges(config, old, alter.GetPartitionConfig(), alter.GetColumns(), appData, serverless, error)
            || !TPartitionConfigMerger::VerifyAlterParams(old, config, appData, shadowData, error))
        {
            return TRefusal{StatusInvalidParameter, error};
        }
        if (!c.Tx.GetInternal() && (refusal = CheckInternalFields(*table, alter))) {
            return *refusal;
        }
        *alter.MutablePartitionConfig() = std::move(config);

        const auto domain = c.Target.DomainInfo();
        auto result = TTableInfo::CreateAlterData(table, alter, *appData->TypeRegistry, domain->GetSchemeLimits(), *domain,
            NRowTable::SchemaFeatures(appData->FeatureFlags.GetDisablePgCompatibility()), error, sequences, c.Tx.GetInternal(), tiering);
        if (!result) {
            return TRefusal{StatusInvalidParameter, error};
        }
        return result;
    }

    // What the readers of the table can take.

    static std::optional<TRefusal> CheckDroppedColumns(const TCheckContext& c) {
        THashSet<TString> dropped;
        for (const auto& column : c.Tx.GetAlterTable().GetDropColumns()) {
            dropped.insert(column.GetName());
        }
        for (const auto& path : NRowTable::LiveIndexes(c.Target)) {
            const auto& index = *c.SS.Indexes.at(path->PathId);
            for (const auto& [columns, reason] : {
                std::pair(&index.IndexKeys, "table has an index with that column"),
                std::pair(&index.IndexDataColumns, "table index covers that column")})
            {
                if (const auto* column = FindIfPtr(*columns, [&](const auto& name) { return dropped.contains(name); })) {
                    return TRefusal{StatusPreconditionFailed, TStringBuilder() << "Impossible drop column because " << reason
                        << ", column name: " << *column << ", table name: " << c.Target.PathString()
                        << ", index name: " << path.LeafName()};
                }
            }
        }
        return std::nullopt;
    }

    // A replication without schema changes does not carry them to the other side.
    static std::optional<TRefusal> CheckPlainReplication(const TSchema& request, const TTableInfo::TAlterTableInfo& alter) {
        for (const auto& [_, column] : alter.Columns) {
            if (column.CreateVersion == alter.AlterVersion) {
                return TRefusal{StatusPreconditionFailed, "Cannot add columns to replicated table"};
            }
            if (column.DeleteVersion == alter.AlterVersion) {
                return TRefusal{StatusPreconditionFailed, "Cannot drop columns of replicated table"};
            }
        }
        if (AnyOf(request.GetColumns(), [](const auto& column) {
            return column.DefaultValue_case() != NKikimrSchemeOp::TColumnDescription::DEFAULTVALUE_NOT_SET;
        })) {
            return TRefusal{StatusPreconditionFailed, "Cannot alter column defaults on replicated table"};
        }
        return std::nullopt;
    }

    // Records about the schema have names, types and the key, but no defaults and no NOT NULL.
    static std::optional<TRefusal> CheckSchemaReplication(const TSchema& request, const TTableInfo& table) {
        for (const auto& column : request.GetColumns()) {
            if (column.HasDefaultFromLiteral() || column.HasDefaultFromSequence()
                || column.HasDefaultFromExpression() || column.HasEmptyDefault() || column.GetSetNotNullInProgress()
                || (column.HasNotNull() && (column.GetNotNull() || HasColumn(table, column.GetName()))))
            {
                return TRefusal{StatusPreconditionFailed, "Cannot alter column defaults or NOT NULL on replicated table"};
            }
        }
        return std::nullopt;
    }

    static std::optional<TRefusal> CheckStreams(const TCheckContext& c, const TTableInfo& table, const TTableInfo::TAlterTableInfo& alter) {
        bool keyRange = false, schemaChanges = false, plainReplication = false, schemaReplication = false;
        for (const auto& [_, id] : c.Target.Base()->GetChildren()) {
            const auto& path = *c.SS.PathsById.at(id);
            if (!path.IsCdcStream() || path.Dropped()) {
                continue;
            }
            const auto& stream = *c.SS.CdcStreams.at(id);
            const bool replication = path.AsyncReplication.IsDefined();
            keyRange |= stream.PartitioningMode == NKikimrSchemeOp::ECdcStreamPartitioningModeKeyRange;
            schemaChanges |= stream.SchemaChanges;
            plainReplication |= replication && !stream.SchemaChanges;
            schemaReplication |= replication && stream.SchemaChanges;
        }

        if (keyRange && alter.KeyColumnIds.size() > table.KeyColumnIds.size()) {
            return TRefusal{StatusPreconditionFailed, "Key columns cannot be added to a table with a key range CDC stream"};
        }
        if (schemaChanges && AnyOf(alter.PartitionConfigFull().GetColumnFamilies(),
            [](const auto& family) { return family.GetId() != 0 && family.GetName().empty(); }))
        {
            return TRefusal{StatusPreconditionFailed, "SCHEMA_CHANGES requires names for non-default column families"};
        }
        if (auto refusal = CheckDroppedColumns(c)) {
            return refusal;
        }
        const auto& request = c.Tx.GetAlterTable();
        if (plainReplication) {
            if (auto refusal = CheckPlainReplication(request, alter)) {
                return refusal;
            }
        }
        return schemaReplication ? CheckSchemaReplication(request, table) : std::nullopt;
    }

    static TChecked<TNewSchema> Check(const TCheckContext& c, const TOptions& options) {
        const TTableInfo::TPtr table = c.SS.Tables.at(c.Target->PathId);
        THashSet<TString> sequences;
        std::optional<TRefusal> refusal;
        if ((refusal = CheckSequences(c, sequences))
            || (refusal = CheckApplyIf(c)) // before "already set": the client may look at another version
            || (refusal = CheckState(c, *table))
            || (refusal = CheckActivation(c, table->ReplicationConfig()))
            || (refusal = CheckOwner(c, table->ReplicationConfig())))
        {
            return *refusal;
        }

        auto schema = MakeSchema(c, options, table, sequences);
        if (const auto* error = std::get_if<TRefusal>(&schema)) {
            return *error;
        }
        TNewSchema result{.Alter = std::get<0>(schema)};
        if ((refusal = CheckStreams(c, *table, *result.Alter))) {
            return *refusal;
        }
        if (TString error; c.SS.IsStorageConfigLogic(table) && !c.Raw()->GetBindingsRoomsChanges(c.Target.GetPathIdForDomain(),
            table->GetPartitions(), result.Alter->PartitionConfigFull(), result.Rooms, error))
        {
            return TRefusal{StatusInvalidParameter, error};
        }
        *result.Alter->TableDescriptionFull->MutableActivateCdcStreams() = c.Tx.GetAlterTable().GetActivateCdcStreams();
        return result;
    }

    // Changes.

    static void SetShardConfig(TApplyContext& c, const TShardIdx& idx, const NKikimrSchemeOp::TPartitionConfig& config) {
        auto& configs = c.SS.Tables.at(c.PathId())->PerShardPartitionConfig;
        const auto* found = configs.FindPtr(idx);
        c.Changes.OnUndo([id = c.PathId(), idx, old = found ? std::make_optional(*found) : std::nullopt](TSchemeShard& ss) {
            auto& configs = ss.Tables.at(id)->PerShardPartitionConfig;
            if (old) {
                configs[idx] = *old;
            } else {
                configs.erase(idx);
            }
        });
        configs[idx] = config;
        c.Changes.Rows([idx, config](TSchemeShard& ss, NIceDb::TNiceDb& db) { ss.PersistAddTableShardPartitionConfig(db, idx, config); });
    }

    static void Apply(TApplyContext& c, TNewSchema& data) {
        auto& table = c.Changes.Edit<TTableInfo>(c.PathId());
        table.PrepareAlter(data.Alter);
        c.Changes.Rows([id = c.PathId(), alter = data.Alter](TSchemeShard& ss, NIceDb::TNiceDb& db) {
            ss.PersistAddAlterTable(db, id, alter);
        });

        NRowTable::UsePartitions(c, table.NeedRecreateParts() ? TTxState::CreateParts : TTxState::ConfigureParts);
        for (auto& part : c.TxState->Shards) {
            const auto change = data.Rooms.find(GetPoolsMapping(c.SS.ShardInfos.at(part.Idx).BindedChannels));
            if (change == data.Rooms.end()) {
                continue;
            }
            if (change->second.ChannelsBindingsUpdated) {
                c.Changes.EditShard(part.Idx).BindedChannels = change->second.ChannelsBindings;
                part.Operation = TTxState::CreateParts; // the tablet gets new channels only from Hive
            }
            SetShardConfig(c, part.Idx, change->second.PerShardConfig);
        }
    }

    // The list of tables in the index has their versions.
    static bool IndexHasToFollow(const TStepContext& c, const TTableInfo::TAlterTableInfo& alter) {
        const auto* index = c.SS.Indexes.FindPtr(c.ParentPathId());
        const auto& config = alter.PartitionConfigCompatible();
        return index
            && (*index)->Type == NKikimrSchemeOp::EIndexTypeGlobalUnique
            && (*index)->State == NKikimrSchemeOp::EIndexStateReady
            && config.HasShadowData() && !config.GetShadowData();
    }

    static void OnPlan(TStepContext& c) {
        const TTableInfo::TPtr table = &c.Changes.Edit<TTableInfo>(c.PathId());
        const auto alter = table->AlterData;
        if (alter->TableDescriptionFull) {
            for (const auto& proto : alter->TableDescriptionFull->GetActivateCdcStreams()) {
                const auto id = TPathId::FromProto(proto);
                auto& stream = c.Changes.Edit<TCdcStreamInfo>(id);
                stream.CreateNextVersion()->State = NKikimrSchemeOp::ECdcStreamStateReady;
                stream.FinishAlter();
                c.Changes.Publish(id);
            }
        }
        if (IndexHasToFollow(c, *alter)) {
            c.Changes.ChildrenChanged(c.ParentPathId());
        }

        table->FinishAlter();
        c.Changes.Rows([id = c.PathId(), table](TSchemeShard& ss, NIceDb::TNiceDb& db) { ss.PersistTableAltered(db, id, table); });
        c.Target->SetAsyncReplica(table->IsAsyncReplica());
        NRowTable::SyncTtl(c, table);
    }
};

using TAlterTablePart = TDeclared<TAlterTable>;

} // namespace

DECL_PART_FACTORY(CreateAlterTable, TAlterTable)

ISubOperation::TPtr CreateFinalizeBuildIndexImplTable(TOperationId id, const TTxTransaction& tx) {
    return MakeSubOperation<TAlterTablePart>(id, tx, TAlterTable::TOptions{.AllowShadowData = true});
}

ISubOperation::TPtr CreateFinalizeBuildIndexImplTable(TOperationId id, TTxState::ETxState state) {
    return CreateAlterTable(id, state);
}

} // namespace NKikimr::NSchemeShard
