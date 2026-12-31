#pragma once

#include <ydb/core/tx/schemeshard/declarative/declared.h>

#include <ydb/core/base/appdata.h>

#include <util/generic/algorithm.h>

#include <ranges>

// Shared by the parts that work on a row table.
namespace NKikimr::NSchemeShard::NDecl::NRowTable {

// Create and drop: an index gets a new version only when its implementation table goes away, a table never.
inline bool CountsChildren(const TPathElement& parent, bool dropped) {
    return parent.IsLikeDirectory() && (dropped || !parent.IsTableIndex());
}

// All partitions take part. Splits that already run must end first.
inline void UsePartitions(TApplyContext& c, TTxState::ETxState step) {
    const auto& table = *c.SS.Tables.at(c.PathId());
    for (const auto* partition : table.GetPartitions()) {
        c.Changes.UseShard(*c.TxState, partition->ShardIdx, step);
    }
    for (const auto& split : table.GetSplitOpsInFlight()) {
        c.OnComplete.Dependence(split.GetTxId(), c.Id.GetTxId());
    }
}

// Starts or stops the erasing of expired rows after the settings of the table have changed.
inline void SyncTtl(TStepContext& c, const TTableInfo::TPtr& table) {
    auto& lags = c.SS.TabletCounters->Percentile()[COUNTER_NUM_SHARDS_BY_TTL_LAG];
    if (table->IsTTLEnabled()) {
        if (!c.SS.TTLEnabledTables.emplace(c.PathId(), table).second) {
            return;
        }
        c.Changes.AddGauge(COUNTER_TTL_ENABLED_TABLE_COUNT, 1);
        table->ScheduleAllCondErase();
        for (const auto& shard : table->GetPartitionStore() | std::views::values) {
            shard.LastCondEraseLag = c.Ctx.Now() - shard.LastCondErase;
            lags.IncrementFor(shard.LastCondEraseLag->Seconds());
        }
    } else if (c.SS.TTLEnabledTables.erase(c.PathId())) {
        c.Changes.AddGauge(COUNTER_TTL_ENABLED_TABLE_COUNT, -1);
        table->ClearCondEraseSchedule();
        for (const auto& shard : table->GetPartitionStore() | std::views::values) {
            if (auto& lag = shard.LastCondEraseLag) {
                lags.DecrementFor(lag->Seconds());
                lag.Clear();
            }
        }
    }
}

inline std::optional<TRefusal> CheckDetailedMetrics(const NKikimrSchemeOp::TTableDescription& schema, bool create) {
    if (!schema.HasDetailedMetricsSettings()) {
        return std::nullopt;
    }
    if (!AppData()->FeatureFlags.GetEnableDataShardDetailedMetrics()) {
        return TRefusal{NKikimrScheme::StatusInvalidParameter,
            "The detailed metrics settings are specified in the request, "
            "but the detailed metrics feature is disabled by the corresponding "
            "feature flag (EnableDataShardDetailedMetrics)"};
    }
    if (TString error; !ValidateTableDetailedMetricsSettings(create, schema.GetDetailedMetricsSettings(), error)) {
        return TRefusal{NKikimrScheme::StatusInvalidParameter, error};
    }
    return std::nullopt;
}

inline TTableInfo::TCreateAlterDataFeatureFlags SchemaFeatures(bool disablePg) {
    const auto& flags = AppData()->FeatureFlags;
    return {
        .EnableTablePgTypes = flags.GetEnableTablePgTypes(),
        .DisablePgCompatibility = disablePg,
        .EnableTableDatetime64 = flags.GetEnableTableDatetime64(),
        .EnableParameterizedDecimal = flags.GetEnableParameterizedDecimal(),
        .EnableDetailedMetrics = flags.GetEnableDataShardDetailedMetrics(),
        .EnableColumnStatistics = flags.GetEnableColumnStatistics(),
        .EnableGeneratedStored = flags.GetEnableGeneratedStored(),
        .EnableGeneratedVirtual = flags.GetEnableGeneratedVirtual(),
        .EnableDataTiering = flags.GetEnableDataTiering(),
        .EnableDefaultFromExpression = flags.GetEnableDefaultFromExpression(),
        .EnableAddColumnGeneratedVirtual = flags.GetEnableAddColumnGeneratedVirtual(),
    };
}

// The indexes of the table that are not dropped.
inline TVector<TPath> LiveIndexes(const TPath& table) {
    TVector<TPath> result;
    for (const auto& [name, _] : table.Base()->GetChildren()) {
        const auto child = table.Child(name);
        if (child->IsTableIndex() && !child->Dropped()) {
            result.push_back(child);
        }
    }
    return result;
}

template <class TMessage>
bool HasOnlyFields(const TMessage& message, const THashSet<TString>& names) {
    std::vector<const google::protobuf::FieldDescriptor*> fields;
    message.GetReflection()->ListFields(message, &fields);
    return AllOf(fields, [&](const auto* field) { return names.contains(field->name()); });
}

inline bool DropsNotNull(const NKikimrSchemeOp::TColumnDescription& column) {
    return !column.HasType() && column.HasNotNull() && !column.GetNotNull(); // a new column has a type
}

// Some indexes need a document id that is never null.
std::optional<TRefusal> CheckIndexNotNull(const TSchemeShard& ss, const TPath& index, const NKikimrSchemeOp::TTableDescription& alter);

} // namespace NKikimr::NSchemeShard::NDecl::NRowTable
