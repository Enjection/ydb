#include <ydb/core/tx/schemeshard/declarative/declared.h>
#include <ydb/core/tx/schemeshard/declarative/requests/index_impl_tables.h>

#include <ydb/core/base/kmeans_clusters.h>
#include <ydb/core/tablet_flat/base/bloom_filter_defaults.h>

namespace NKikimr::NSchemeShard {

namespace NOperation {

using TCreateIndexedTableTag = TSchemeTxTraits<NKikimrSchemeOp::EOperationType::ESchemeOpCreateIndexedTable>;

template <>
std::optional<TString> GetTargetName<TCreateIndexedTableTag>(TCreateIndexedTableTag, const TTxTransaction& tx) {
    return tx.GetCreateIndexedTable().GetTableDescription().GetName();
}

template <>
bool SetName<TCreateIndexedTableTag>(TCreateIndexedTableTag, TTxTransaction& tx, const TString& name) {
    tx.MutableCreateIndexedTable()->MutableTableDescription()->SetName(name);
    return true;
}

} // namespace NOperation

namespace {

using namespace NDecl;
using namespace NTableIndex;
using enum NKikimrScheme::EStatus;

using TRequest = NKikimrSchemeOp::TIndexedTableCreationConfig;
using TRefused = std::optional<TRefusal>;

// A fulltext index needs one integer as the id of a document. If the primary key is something else,
// the table gets a row id column with a sequence and a unique index over it.
TRefused AddRowId(const TSchemeShard& ss, TRequest& request) {
    bool needColumn = false;
    bool needUniqueIndex = false;
    for (auto& index : *request.MutableIndexDescription()) {
        TString error;
        const auto found = ClassifyFulltextRowIdForCreate(request, index, error);
        switch (found.Plan) {
        case EFulltextRowIdPlan::NotApplicable:
        case EFulltextRowIdPlan::LegacyIntegerPk:
            continue;
        case EFulltextRowIdPlan::Error:
            return TRefusal{StatusInvalidParameter, error};
        case EFulltextRowIdPlan::Reuse:
            break;
        case EFulltextRowIdPlan::Provision:
            if (!ss.EnableInitialUniqueIndex) {
                return TRefusal{StatusPreconditionFailed, TStringBuilder() << "Auto-provisioning '" << NTableIndex::NFulltext::RowIdColumn
                    << "' for a fulltext/JSON index on a non-integer-PK table requires the unique-index feature"};
            }
            needColumn |= found.NeedColumn;
            needUniqueIndex |= found.NeedUniqueIndex;
            break;
        }
        index.MutableFulltextIndexDescription()->SetUseRowIdAsDocId(true);
    }
    if (needColumn) {
        auto& column = *request.MutableTableDescription()->AddColumns();
        column.SetName(NTableIndex::NFulltext::RowIdColumn);
        column.SetType("Uint64");
        column.SetNotNull(true);
        column.SetDefaultFromSequence(NTableIndex::NFulltext::RowIdSequenceName);
        request.AddSequenceDescription()->SetName(NTableIndex::NFulltext::RowIdSequenceName);
    }
    if (needUniqueIndex) {
        auto& index = *request.AddIndexDescription();
        index.SetName(NTableIndex::NFulltext::RowIdUniqueIndexName);
        index.SetType(NKikimrSchemeOp::EIndexTypeGlobalUnique);
        index.AddKeyColumnNames(NTableIndex::NFulltext::RowIdColumn);
    }
    return std::nullopt;
}

// Checks the request, completes it and makes the parts.
class TIndexedTable {
    using TIndex = NKikimrSchemeOp::TIndexCreationConfig;

    const TPlanContext& C;
    TRequest Request;
    NKikimrSchemeOp::TTableDescription& Description;
    const TPath WorkingDir;
    const TPath Table;
    const bool BloomIsSetting; // a bloom filter is a setting of the table and not an object
    THashMap<TString, TTableColumns> Indexes;
    THashSet<ui32> BloomPrefixes;
    THashSet<TString> Sequences;

    bool IsSetting(const TIndex& index) const {
        return BloomIsSetting && GetIndexType(index) == NKikimrSchemeOp::EIndexTypeLocalBloomFilter;
    }

    TRefused CheckName(const TPath& path, TString what) const {
        if (!path.IsValidLeafName(C.Operation.UserToken.Get(), what)) {
            return TRefusal{StatusSchemeError, what};
        }
        return std::nullopt;
    }

    TRefused CheckTable() const {
        if (WorkingDir.IsEmpty()) {
            return TRefusal{StatusPathDoesNotExist, "parent path hasn't been resolved"};
        }
        const auto checks = WorkingDir.Check();
        checks
            .IsResolved()
            .FailOnRestrictedCreateInTempZone(C.Tx.GetAllowCreateInTempDir());
        if (!checks) {
            return TRefusal::From(checks);
        }
        if (auto refusal = CheckName(Table, "invalid table name: ")) {
            return refusal;
        }
        if (Description.GetIsBackup()) {
            return TRefusal{StatusInvalidParameter, "Cannot create table with explicit 'IsBackup' property"};
        }
        return std::nullopt;
    }

    TRefused CheckLimits() const {
        const auto domain = Table.DomainInfo();
        const ui32 tableShards = TTableInfo::ShardsToCreate(Description);
        ui32 indexes = 0;
        ui32 paths = 1;
        ui32 shards = tableShards;
        ui32 shardsPerPath = tableShards;
        bool sequences = false;
        for (const auto& index : Request.GetIndexDescription()) {
            if (IsSetting(index)) {
                continue;
            }
            const auto counts = GetIndexObjectCounts(index);
            indexes += 1;
            paths += 1 + counts.IndexTableCount + counts.SequenceCount;
            shards += counts.IndexTableShards;
            shardsPerPath = Max<ui32>(shardsPerPath, counts.ShardsPerPath);
            sequences |= counts.SequenceCount > 0;
        }
        if (sequences && domain->GetSequenceShards().empty()) {
            ++shards;
        }

        const auto maxIndexes = domain->GetSchemeLimits().MaxTableIndices;
        if (indexes > maxIndexes) {
            return TRefusal{StatusResourceExhausted, TStringBuilder() << "indexes count has reached maximum value in the table"
                << ", children limit for dir in domain: " << maxIndexes
                << ", intention to create new children: " << indexes};
        }
        const auto checks = Table.Check();
        checks.PathsLimit(paths);
        if (!C.Tx.GetInternal()) {
            checks
                .PathShardsLimit(shardsPerPath)
                .ShardsLimit(shards);
        }
        if (!checks) {
            return TRefusal{StatusResourceExhausted, checks.GetError()};
        }
        return std::nullopt;
    }

    TRefused CheckNewIndexName(const TIndex& index) const {
        if (auto refusal = CheckName(Table.Child(index.GetName()), "invalid table index name: ")) {
            return refusal;
        }
        if (Indexes.contains(index.GetName())) {
            return TRefusal{StatusInvalidParameter, TStringBuilder()
                << "Can't create indexes with not unique names for table, for example: " << index.GetName()};
        }
        return std::nullopt;
    }

    // The table has the filter, the index only names it.
    TRefused PrepareLocalIndex(TIndex& index) {
        const ui32 prefix = index.KeyColumnNamesSize();
        if (GetIndexType(index) != NKikimrSchemeOp::EIndexTypeLocalBloomFilter || !prefix) {
            return TRefusal{StatusInvalidParameter, TStringBuilder() << "Local index '" << index.GetName()
                << "' must be a local bloom filter over a non-empty primary-key prefix"};
        }
        if (auto refusal = CheckNewIndexName(index)) {
            return refusal;
        }
        const double fpp = NTable::GetBloomFilterFpp(index.GetBloomFilterDescription());
        if (!IsSetting(index)) {
            // Older replication controllers can omit it, and a stored description must not be empty.
            index.MutableBloomFilterDescription()->SetFalsePositiveProbability(fpp);
            return std::nullopt;
        }
        if (index.DataColumnNamesSize() || !NTable::IsBloomFilterKeyPrefix(index.GetKeyColumnNames(), Description.GetKeyColumnNames())) {
            return TRefusal{StatusInvalidParameter, "A row bloom filter must cover a primary key prefix and have no data columns"};
        }
        if (!BloomPrefixes.insert(prefix).second) {
            return TRefusal{StatusInvalidParameter, "Duplicate Bloom filter prefix"};
        }
        auto& setting = *Description.MutablePartitionConfig()->AddByKeyFilterPrefixes();
        setting.SetPrefixLength(prefix);
        setting.SetFalsePositiveProbability(fpp);
        return std::nullopt;
    }

    static TRefused PrepareVectorSettings(TIndex& index) {
        const bool hnsw = GetIndexType(index) == NKikimrSchemeOp::EIndexTypeGlobalHnsw;
        auto& settings = hnsw
            ? *index.MutableHnswIndexDescription()->MutableSettings()
            : *index.MutableVectorIndexKmeansTreeDescription()->MutableSettings();
        TString error;
        const bool valid = hnsw
            ? NKikimr::NKMeans::AutoSelectHnswSettings(settings, 0, error)
            : NKikimr::NKMeans::ValidateSettingsPartial(settings, error);
        if (!valid) {
            return TRefusal{StatusInvalidParameter, error};
        }
        if (NKikimr::NKMeans::NeedsVectorSettingsAutoSelect(settings.settings())) {
            return TRefusal{StatusPreconditionFailed,
                "Cannot build vector index: table is empty and vector_type/vector_dimension were not specified"};
        }
        return std::nullopt;
    }

    TRefused PrepareSettings(TIndex& index) const {
        if (auto refusal = CheckIndexType(C.SS, index)) {
            return refusal;
        }
        switch (GetIndexType(index)) {
        case NKikimrSchemeOp::EIndexTypeGlobalUnique:
            if (!C.SS.EnableInitialUniqueIndex) {
                return TRefusal{StatusPreconditionFailed, "Unique constraint feature is disabled"};
            }
            return std::nullopt;
        case NKikimrSchemeOp::EIndexTypeGlobalVectorKmeansTree:
        case NKikimrSchemeOp::EIndexTypeGlobalHnsw:
            return PrepareVectorSettings(index);
        case NKikimrSchemeOp::EIndexTypeGlobalFulltextPlain:
        case NKikimrSchemeOp::EIndexTypeGlobalFulltextRelevance:
        case NKikimrSchemeOp::EIndexTypeGlobalFulltextCompact:
        case NKikimrSchemeOp::EIndexTypeGlobalFulltextCompactRelevance:
            if (TString error; !NKikimr::NFulltext::ValidateSettings(index.GetFulltextIndexDescription().GetSettings(), error)) {
                return TRefusal{StatusInvalidParameter, error};
            }
            return std::nullopt;
        default:
            return std::nullopt;
        }
    }

    TRefused PrepareIndexes() {
        for (auto& index : *Request.MutableIndexDescription()) {
            const auto type = GetIndexType(index);
            TTableColumns columns;
            if (TTableIndexInfo::IsLocalIndex(type)) {
                if (auto refusal = PrepareLocalIndex(index)) {
                    return refusal;
                }
            } else {
                if (auto refusal = PrepareSettings(index)) {
                    return refusal;
                }
                if (auto refusal = CheckNewIndexName(index)) {
                    return refusal;
                }
                if (IsDeleteTtlEnabled(Description.GetTTLSettings()) && !DoesIndexSupportTTL(type)) {
                    return TRefusal{StatusInvalidParameter, TStringBuilder() << "Table with " << type << " index doesn't support TTL"};
                }
                const bool uniform = index.IndexImplTableDescriptionsSize() && index.GetIndexImplTableDescriptions(0).HasUniformPartitionsCount();
                NKikimrScheme::EStatus status;
                TString error;
                if (!CommonCheck(Description, index, Table.DomainInfo()->GetSchemeLimits(), uniform, columns, status, error)) {
                    return TRefusal{status, error};
                }
            }
            Indexes.emplace(index.GetName(), std::move(columns));
        }
        return std::nullopt;
    }

    TRefused CheckSequences() {
        for (const auto& sequence : Request.GetSequenceDescription()) {
            const auto& name = sequence.GetName();
            if (auto refusal = CheckName(Table.Child(name), "invalid sequence name: ")) {
                return refusal;
            }
            if (Indexes.contains(name) || Sequences.contains(name)) {
                return TRefusal{StatusInvalidParameter, TStringBuilder()
                    << "Can't create sequences with non-unique names for table, for example: " << name};
            }
            if (TString error; !TSequenceInfo::ValidateCreate(sequence, error)) {
                return TRefusal{StatusSchemeError, error};
            }
            Sequences.insert(name);
        }
        return std::nullopt;
    }

    TRefused CheckColumns() const {
        const auto& flags = AppData()->FeatureFlags;
        const auto keys = ExtractInfo(Description).Keys;
        for (const auto& column : Description.GetColumns()) {
            const auto& name = column.GetName();
            if (column.GetNotNull()) {
                const bool isKey = IsIn(keys, name);
                if (isKey && !flags.GetEnableNotNullColumns()) {
                    return TRefusal{StatusPreconditionFailed, TStringBuilder() << "It is not allowed to create not null pk: " << name};
                }
                if (!isKey && !flags.GetEnableNotNullDataColumns()) {
                    return TRefusal{StatusPreconditionFailed, TStringBuilder() << "It is not allowed to create not null data column: " << name};
                }
            }
            if (!column.HasDefaultFromSequence()) {
                continue;
            }
            const auto& sequence = column.GetDefaultFromSequence();
            if (sequence.StartsWith('/')) {
                return TRefusal{StatusInvalidParameter, TStringBuilder()
                    << "Using non-local sequences in tables not supported, e.g. column '" << name << "' using sequence '" << sequence << "'"};
            }
            if (!Sequences.contains(sequence)) {
                return TRefusal{StatusInvalidParameter, TStringBuilder()
                    << "Cannot specify default from an unknown sequence, e.g. column '" << name << "' using sequence '" << sequence << "'"};
            }
        }
        return std::nullopt;
    }

    TTxTransaction Part(const TString& workingDir, NKikimrSchemeOp::EOperationType type) const {
        auto tx = TransactionTemplate(workingDir, type);
        tx.SetFailOnExist(C.Tx.GetFailOnExist());
        tx.SetAllowCreateInTempDir(C.Tx.GetAllowCreateInTempDir());
        tx.SetInternal(C.Tx.GetInternal());
        return tx;
    }

    void PlanSequence(TRequestPlan& plan, const TString& table, const NKikimrSchemeOp::TSequenceDescription& sequence) const {
        auto tx = Part(table, NKikimrSchemeOp::ESchemeOpCreateSequence);
        *tx.MutableSequence() = sequence;
        plan.Add(DECL_PART(CreateNewSequence), tx);
    }

    void PlanImplTable(TRequestPlan& plan, const TString& indexPath, const TIndex& index, TImplTable& impl) const {
        const auto type = GetIndexType(index);
        if (AppData()->FeatureFlags.GetEnableDataShardDetailedMetrics() && Description.HasDetailedMetricsSettings()) {
            *impl.Table.MutableDetailedMetricsSettings() = Description.GetDetailedMetricsSettings();
        }
        // Tables of a replica are replicated too. An async index is kept by the replica itself.
        if (Description.GetReplicationConfig().GetMode() == NKikimrSchemeOp::TTableReplicationConfig::REPLICATION_MODE_READ_ONLY
            && type != NKikimrSchemeOp::EIndexTypeGlobalAsync)
        {
            *impl.Table.MutableReplicationConfig() = Description.GetReplicationConfig();
        }

        const auto tablePath = indexPath + "/" + impl.Table.GetName();
        auto tx = Part(indexPath, NKikimrSchemeOp::ESchemeOpCreateTable);
        *tx.MutableCreateTable() = impl.Table;
        plan.Add(DECL_PART(CreateNewTable), tx, impl.LocalSequences());

        if (auto& sequence = impl.Sequence) {
            if (IsVectorIndex(type)) { // a build sets the range later
                sequence->SetMinValue(-0x7FFFFFFFFFFFFFFF);
                sequence->SetMaxValue(-1);
                sequence->SetStartValue(NTableIndex::NKMeans::SetPostingParentFlag(1));
                sequence->SetRestart(true);
            }
            PlanSequence(plan, tablePath, *sequence);
        }
    }

    TRequestPlan MakeParts() const {
        const TString tablePath = C.Tx.GetWorkingDir() + "/" + Description.GetName();
        TRequestPlan plan;

        auto table = Part(C.Tx.GetWorkingDir(), NKikimrSchemeOp::ESchemeOpCreateTable);
        *table.MutableCreateTable() = Description;
        if (C.Tx.HasAlterUserAttributes()) {
            *table.MutableAlterUserAttributes() = C.Tx.GetAlterUserAttributes();
        }
        if (C.Tx.HasModifyACL()) {
            *table.MutableModifyACL() = C.Tx.GetModifyACL();
        }
        plan.Add(DECL_PART(CreateNewTable), table, Sequences);

        for (const auto& index : Request.GetIndexDescription()) {
            if (IsSetting(index)) {
                continue;
            }
            auto tx = Part(tablePath, NKikimrSchemeOp::ESchemeOpCreateTableIndex);
            *tx.MutableCreateTableIndex() = index;
            tx.MutableCreateTableIndex()->SetType(GetIndexType(index));
            plan.Add(DECL_PART(CreateNewTableIndex), tx);
            for (auto& impl : CalcImplTables(Description, Description.GetPartitionConfig(), index, Indexes.at(index.GetName()))) {
                PlanImplTable(plan, tablePath + "/" + index.GetName(), index, impl);
            }
        }
        for (const auto& sequence : Request.GetSequenceDescription()) {
            PlanSequence(plan, tablePath, sequence);
        }
        return plan;
    }

public:
    TIndexedTable(const TPlanContext& c, TRequest&& request)
        : C(c)
        , Request(std::move(request))
        , Description(*Request.MutableTableDescription())
        , WorkingDir(c.Resolve(c.Tx.GetWorkingDir()))
        , Table(WorkingDir.IsEmpty() ? WorkingDir : WorkingDir.Child(Description.GetName()))
        , BloomIsSetting(!c.Tx.GetInternal() && !AppData()->FeatureFlags.GetEnableLocalIndexAsSchemeObject())
    {
    }

    TPlanned Plan() {
        if (auto refusal = CheckTable()) {
            return *refusal;
        }
        if (auto refusal = CheckLimits()) {
            return *refusal;
        }
        if (auto refusal = PrepareIndexes()) {
            return *refusal;
        }
        if (auto refusal = CheckSequences()) {
            return *refusal;
        }
        if (auto refusal = CheckColumns()) {
            return *refusal;
        }
        return MakeParts();
    }
};

TPlanned PlanIndexedTable(const TPlanContext& c) {
    TRequest request = c.Tx.GetCreateIndexedTable();
    if (auto refusal = AddRowId(c.SS, request)) {
        return *refusal;
    }
    return TIndexedTable(c, std::move(request)).Plan();
}

} // namespace

DECL_PLANNER(CreateIndexedTable, PlanIndexedTable)

} // namespace NKikimr::NSchemeShard
