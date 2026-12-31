#pragma once

#include <ydb/core/tx/schemeshard/declarative/declared.h>

// Shared by the copy and the move of a table.
namespace NKikimr::NSchemeShard::NDecl {

inline TPath SourceOf(const TStepContext& c) {
    return TPath::Init(c.TxState.SourcePathId, &c.SS);
}

inline void WaitForSplits(TApplyContext& c, const TPathId& tableId) {
    for (const auto& split : c.SS.Tables.at(tableId)->GetSplitOpsInFlight()) {
        c.OnComplete.Dependence(split.GetTxId(), c.Id.GetTxId());
    }
}

inline THashSet<TString> LocalSequences(const TSchemeShard& ss, const TPath& table) {
    THashSet<TString> names;
    for (const auto& [name, id] : table.Base()->GetChildren()) {
        const auto child = table.Child(name);
        if (child.IsSequence() && !child.IsDeleted()) {
            names.insert(ss.Sequences.at(id)->Description.GetName());
        }
    }
    return names;
}

// The new table begins to erase its expired rows.
inline void StartTtl(TStepContext& c) {
    const auto table = c.SS.Tables.at(c.PathId());
    if (!table->IsTTLEnabled() || !c.SS.TTLEnabledTables.emplace(c.PathId(), table).second) {
        return;
    }
    c.Changes.AddGauge(COUNTER_TTL_ENABLED_TABLE_COUNT, 1);
    for (const auto* shard : table->GetPartitions()) {
        shard->LastCondEraseLag = c.Ctx.Now() - shard->LastCondErase;
        c.SS.TabletCounters->Percentile()[COUNTER_NUM_SHARDS_BY_TTL_LAG].IncrementFor(shard->LastCondEraseLag->Seconds());
    }
}

inline void AddFormatGauge(TChanges& changes, const TTableInfo& table) {
    changes.AddGauge(table.PartitionsInShardIdxFormat ? COUNTER_FORMAT_SHARDIDX_TABLE_COUNT : COUNTER_FORMAT_POSITION_TABLE_COUNT, 1);
}

// The version of an index follows its table and its implementation tables.
inline void RaiseIndex(TStepContext& c, const TPathId& id, ui64 version) {
    if (c.SS.Indexes.contains(id) && !c.SS.PathsById.at(id)->Dropped() && c.Changes.RaiseIndexVersion(id, version)) {
        c.Changes.Publish(id);
    }
}

inline void RaiseChildIndexes(TStepContext& c, const TPath& table, ui64 version) {
    for (const auto& [_, child] : table.Base()->GetChildren()) {
        RaiseIndex(c, child, version);
    }
}

} // namespace NKikimr::NSchemeShard::NDecl
