#pragma once

#include <ydb/core/tx/schemeshard/declarative/plan.h>
#include <ydb/core/tx/schemeshard/index/index_utils.h>

namespace NKikimr::NSchemeShard::NDecl {

// A table that stores an index.
struct TImplTable {
    NKikimrSchemeOp::TTableDescription Table;
    std::optional<NKikimrSchemeOp::TSequenceDescription> Sequence; // lives inside the table

    THashSet<TString> LocalSequences() const {
        return Sequence ? THashSet<TString>{Sequence->GetName()} : THashSet<TString>{};
    }
};

inline bool IsVectorIndex(NKikimrSchemeOp::EIndexType type) {
    return type == NKikimrSchemeOp::EIndexTypeGlobalVectorKmeansTree || type == NKikimrSchemeOp::EIndexTypeGlobalHnsw;
}

// Partitioning that the user wants for one of the tables, if the user has described all of them.
inline NKikimrSchemeOp::TTableDescription UserImplTable(const NKikimrSchemeOp::TIndexCreationConfig& index, int position, int count) {
    return index.IndexImplTableDescriptionsSize() == size_t(count)
        ? index.GetIndexImplTableDescriptions(position)
        : NKikimrSchemeOp::TTableDescription();
}

// The table that holds the entries of a fulltext index.
inline NKikimrSchemeOp::TTableDescription UserFulltextTable(const NKikimrSchemeOp::TIndexCreationConfig& index) {
    const auto type = NTableIndex::GetIndexType(index);
    return type == NKikimrSchemeOp::EIndexTypeGlobalFulltextRelevance || type == NKikimrSchemeOp::EIndexTypeGlobalFulltextCompactRelevance
        ? UserImplTable(index, NTableIndex::NFulltext::PostingTablePosition, 4)
        : UserImplTable(index, 0, 1);
}

// Tables of an index in the order of their parts. TBase: a stored table or a description of a new one.
template <class TBase>
TVector<TImplTable> CalcImplTables(const TBase& base, const NKikimrSchemeOp::TPartitionConfig& config,
    const NKikimrSchemeOp::TIndexCreationConfig& index, const NTableIndex::TTableColumns& columns)
{
    using namespace NTableIndex;

    const auto type = GetIndexType(index);
    const auto& keys = index.GetKeyColumnNames();
    const auto& fulltext = index.GetFulltextIndexDescription();
    THashSet<TString> data{index.GetDataColumnNames().begin(), index.GetDataColumnNames().end()};
    TVector<TImplTable> result;
    const auto add = [&](NKikimrSchemeOp::TTableDescription table) -> TImplTable& {
        return result.emplace_back(TImplTable{std::move(table), std::nullopt});
    };

    switch (type) {
    case NKikimrSchemeOp::EIndexTypeGlobal:
    case NKikimrSchemeOp::EIndexTypeGlobalAsync:
        add(CalcImplTableDesc(base, columns, UserImplTable(index, 0, 1), 0));
        break;
    case NKikimrSchemeOp::EIndexTypeGlobalUnique:
        add(CalcImplTableDesc(base, columns, UserImplTable(index, 0, 1), keys.size()));
        break;
    case NKikimrSchemeOp::EIndexTypeGlobalVectorKmeansTree:
    case NKikimrSchemeOp::EIndexTypeGlobalHnsw: {
        const bool prefixed = keys.size() > 1;
        const int count = prefixed ? 3 : 2;
        if (type == NKikimrSchemeOp::EIndexTypeGlobalHnsw) {
            data.insert(*keys.rbegin()); // candidates are ranked by the vector itself
        }
        add(CalcVectorKmeansTreeLevelImplTableDesc(config, UserImplTable(index, NTableIndex::NKMeans::LevelTablePosition, count)));
        add(CalcVectorKmeansTreePostingImplTableDesc(base, config, data, UserImplTable(index, NTableIndex::NKMeans::PostingTablePosition, count)));
        if (prefixed) {
            const THashSet<TString> prefix{keys.begin(), keys.end() - 1};
            auto& table = add(CalcVectorKmeansTreePrefixImplTableDesc(prefix, base, config, columns,
                UserImplTable(index, NTableIndex::NKMeans::PrefixTablePosition, count)));
            table.Sequence.emplace().SetName(NTableIndex::NKMeans::IdColumnSequence);
        }
        break;
    }
    case NKikimrSchemeOp::EIndexTypeGlobalJsonCompact:
    case NKikimrSchemeOp::EIndexTypeGlobalFulltextCompact:
    case NKikimrSchemeOp::EIndexTypeGlobalFulltextCompactRelevance: {
        const auto prefix = GetFulltextPrefixColumns(keys);
        auto& table = add(CalcFulltextCompactImplTableDesc(base, config, UserFulltextTable(index), &fulltext, type, prefix, false));
        // Generations count down.
        const auto last = static_cast<i64>(Max<NTableIndex::NFulltext::TGen>() - 1);
        auto& sequence = table.Sequence.emplace();
        sequence.SetName(NTableIndex::NFulltext::GenSequence);
        sequence.SetStartValue(last);
        sequence.SetIncrement(-1);
        sequence.SetMaxValue(last);
        if (type == NKikimrSchemeOp::EIndexTypeGlobalFulltextCompactRelevance) {
            add(CalcFulltextDocsImplTableDesc(base, config, data, UserImplTable(index, NTableIndex::NFulltext::DocsTablePosition, 4)));
            add(CalcFulltextStatsImplTableDesc(base, config, UserImplTable(index, NTableIndex::NFulltext::StatsTablePosition, 4), prefix));
        }
        break;
    }
    case NKikimrSchemeOp::EIndexTypeGlobalJson:
    case NKikimrSchemeOp::EIndexTypeGlobalFulltextPlain:
    case NKikimrSchemeOp::EIndexTypeGlobalFulltextRelevance: {
        const auto prefix = GetFulltextPrefixColumns(keys);
        add(CalcFulltextImplTableDesc(base, config, data, UserFulltextTable(index), fulltext, type, prefix));
        if (type == NKikimrSchemeOp::EIndexTypeGlobalFulltextRelevance) {
            add(CalcFulltextDocsImplTableDesc(base, config, data, UserImplTable(index, NTableIndex::NFulltext::DocsTablePosition, 4)));
            add(CalcFulltextDictImplTableDesc(base, config, UserImplTable(index, NTableIndex::NFulltext::DictTablePosition, 4), fulltext));
            add(CalcFulltextStatsImplTableDesc(base, config, UserImplTable(index, NTableIndex::NFulltext::StatsTablePosition, 4), prefix));
        }
        break;
    }
    default: // a local index has no tables
        break;
    }
    return result;
}

// Is this type of index allowed? The rule for unique indexes is different in each request.
inline std::optional<TRefusal> CheckIndexType(const TSchemeShard& ss, const NKikimrSchemeOp::TIndexCreationConfig& index) {
    const auto disabled = [](bool enabled, const char* reason) {
        return enabled ? std::nullopt : std::make_optional(TRefusal{NKikimrScheme::StatusPreconditionFailed, reason});
    };
    switch (NTableIndex::GetIndexType(index)) {
    case NKikimrSchemeOp::EIndexTypeGlobal:
    case NKikimrSchemeOp::EIndexTypeGlobalAsync:
    case NKikimrSchemeOp::EIndexTypeGlobalUnique:
    case NKikimrSchemeOp::EIndexTypeGlobalVectorKmeansTree:
        return std::nullopt;
    case NKikimrSchemeOp::EIndexTypeGlobalHnsw:
        return disabled(ss.EnableHnswIndex, "HNSW index support is disabled (EnableHnswIndex)");
    case NKikimrSchemeOp::EIndexTypeGlobalFulltextPlain:
    case NKikimrSchemeOp::EIndexTypeGlobalFulltextRelevance:
    case NKikimrSchemeOp::EIndexTypeGlobalFulltextCompact:
    case NKikimrSchemeOp::EIndexTypeGlobalFulltextCompactRelevance:
        return disabled(ss.EnableFulltextIndex, "Fulltext index support is disabled");
    case NKikimrSchemeOp::EIndexTypeGlobalJson:
    case NKikimrSchemeOp::EIndexTypeGlobalJsonCompact:
        return disabled(ss.EnableJsonIndex, "JSON index support is disabled");
    default:
        return TRefusal{NKikimrScheme::StatusPreconditionFailed, NTableIndex::InvalidIndexType(index.GetType())};
    }
}

} // namespace NKikimr::NSchemeShard::NDecl
