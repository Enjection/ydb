#include "topic_partitions.h"

#include <ydb/core/persqueue/public/partition_index_generator/partition_index_generator.h>
#include <ydb/core/persqueue/public/partition_key_range/partition_key_range.h>
#include <ydb/core/persqueue/public/partition_key_range/partition_key_range_sequence.h>
#include <ydb/core/persqueue/public/utils.h>
#include <ydb/core/tx/schemeshard/common/validation.h>

#include <ydb/services/lib/sharding/sharding.h>

#include <library/cpp/containers/top_keeper/top_keeper.h>

namespace NKikimr::NSchemeShard::NTopicPartitions {

namespace {

using EStatus = NKikimrPQ::ETopicPartitionStatus;

bool IsKeyInside(const TString& key, const TMaybe<TKeyRange>& range, const TTopicInfo::TKeySchema& types) {
    TSerializedCellVec cells;
    if (!TSerializedCellVec::TryParse(key, cells) || !NValidation::IsValidTableKey(cells.GetCells(), types)) {
        return false;
    }
    const auto compare = [&](const TString& bound) {
        const TSerializedCellVec other(bound);
        return CompareTypedCellVectors(cells.GetCells().data(), other.GetCells().data(), types.data(), types.size());
    };
    const TString first = TSerializedCellVec::Serialize(TVector<TCell>(types.size()));
    return compare(range && range->FromBound ? *range->FromBound : first) > 0
        && (!range || !range->ToBound || compare(*range->ToBound) < 0);
}

class TPlanner {
    using TSplit = NKikimrSchemeOp::TPersQueueGroupDescription_TPartitionSplit;
    using TMerge = NKikimrSchemeOp::TPersQueueGroupDescription_TPartitionMerge;
    using TAdded = TTopicInfo::TPartitionToAdd;

public:
    TPlanner(const TTopicInfo& topic, const NKikimrPQ::TPQTabletConfig& config, const TDescription& alter,
            TTopicInfo& result, THashSet<ui32>& parents)
        : Topic(topic)
        , Config(config)
        , Alter(alter)
        , Result(result)
        , Parents(parents)
        , Ids(topic.NextPartitionId)
    {
    }

    TError Run() {
        if (auto error = Reserve()) {
            return error;
        }
        if (auto error = SetRootBounds()) {
            return error;
        }
        for (const auto& split : Alter.GetSplit()) {
            if (auto error = Split(split)) {
                return error;
            }
        }
        for (const auto& merge : Alter.GetMerge()) {
            if (auto error = Merge(merge)) {
                return error;
            }
        }
        if (auto error = Grow()) {
            return error;
        }
        if (const auto valid = Ids.ValidateAllocationSequence(); !valid) {
            return TStringBuilder() << "Split/Merge operation with prescribed partition ids: " << valid.error();
        }
        Result.TotalGroupCount += Result.PartitionsToAdd.size();
        return {};
    }

private:
    // Ids named in the request are taken first, the others get the rest.
    TError Reserve() {
        for (const auto& set : Alter.GetRootPartitionBoundaries()) {
            if (const auto ok = Ids.ReservePartitionIndex(set.GetPartition(), set.GetPartition(), !set.GetCreatePartition()); !ok) {
                return TStringBuilder() << "Set root partition boundaries: " << ok.error();
            }
        }
        for (const auto& split : Alter.GetSplit()) {
            for (const ui32 child : split.GetChildPartitionIds()) {
                if (const auto ok = Ids.ReservePartitionIndex(child, split.GetPartition(), HasOneChild(split)); !ok) {
                    return TStringBuilder() << "Split with prescribed partition ids: " << ok.error();
                }
            }
        }
        for (const auto& merge : Alter.GetMerge()) {
            if (!merge.HasChildPartitionId()) {
                continue;
            }
            if (const auto ok = Ids.ReservePartitionIndex(merge.GetChildPartitionId(), merge.GetPartition(), false); !ok) {
                return TStringBuilder() << "Merge with prescribed partition id: " << ok.error();
            }
        }
        return {};
    }

    TError SetRootBounds() {
        const size_t count = Alter.RootPartitionBoundariesSize();
        if (!count) {
            return {};
        }
        const size_t roots = CountIf(Topic.Partitions, [](const auto& p) { return p.second->ParentPartitionIds.empty(); });
        if (roots > count) {
            return TStringBuilder() << "Only " << count << " root partitions has new bounds, required: " << roots;
        }

        for (const auto& set : Alter.GetRootPartitionBoundaries()) {
            const ui32 id = set.GetPartition();
            TMaybe<TKeyRange> range;
            if (set.HasKeyRange()) {
                range.ConstructInPlace();
                range->DeserializeFromProto(set.GetKeyRange());
            }

            const auto* old = Topic.Partitions.Value(id, nullptr);
            if (!old && !set.GetCreatePartition()) {
                return TStringBuilder() << "Cannot set bounds of non-existing partition: " << id;
            }
            const auto reserved = Ids.GetNextReservedId(id);
            if (!reserved) {
                return TStringBuilder() << (old ? "Set partition bounds:  " : "Create new partition with bounds:  ") << reserved.error();
            }
            if (!old) {
                Add(*reserved, range);
                continue;
            }
            if (set.GetCreatePartition()) {
                return TStringBuilder() << "Partition already exists: " << id;
            }
            if (!old->ParentPartitionIds.empty()) {
                return TStringBuilder() << "Unable to change bounds of non-root partition: " << id;
            }
            if (!Result.KeyRangesToChange.emplace(id, range).second) {
                return TStringBuilder() << "Multiple bounds modifications for the partition " << id;
            }
        }
        return {};
    }

    TError Split(const TSplit& split) {
        const ui32 id = split.GetPartition();
        const auto* partition = Topic.Partitions.Value(id, nullptr);
        if (!partition) {
            return TStringBuilder() << "Splitting partition does not exists: " << id;
        }
        if (auto error = TakeParent(id)) {
            return error;
        }
        if (partition->Status != EStatus::Active) {
            return TStringBuilder() << "Invalid partition status: " << ui32(partition->Status);
        }
        const auto& boundary = split.GetSplitBoundary();
        if (auto error = CheckBoundary(boundary, partition->KeyRange)) {
            return error;
        }
        const size_t children = split.ChildPartitionIdsSize();
        if (children != 0 && children != 2) {
            return TStringBuilder() << "Invalid number of child partitions: " << children;
        }

        const auto ranges = Halves(partition->KeyRange.GetOrElse(TKeyRange{}), boundary);
        const bool oneChild = HasOneChild(split);
        for (const size_t i : {0, 1}) {
            const auto child = children ? Ids.GetNextReservedId(split.GetChildPartitionIds(i)) : Ids.GetNextUnreservedId();
            if (!child) {
                return TStringBuilder() << "Split with prescribed partition ids: " << child.error();
            }
            if (!oneChild) {
                Add(*child, ranges[i], {id});
            } else if (!Topic.Partitions.contains(split.GetChildPartitionIds(i))) {
                Add(*child); // the sibling exists already, this one becomes a root
            }
        }
        return {};
    }

    TError Merge(const TMerge& merge) {
        const ui32 id = merge.GetPartition();
        const auto* partition = Topic.Partitions.Value(id, nullptr);
        if (!partition) {
            return TStringBuilder() << "Merging partition does not exists: " << id;
        }
        if (auto error = TakeParent(id)) {
            return error;
        }
        if (partition->Status != EStatus::Active) {
            return TStringBuilder() << "Invalid partition status: " << ui32(partition->Status);
        }
        const ui32 adjacentId = merge.GetAdjacentPartition();
        const auto* adjacent = Topic.Partitions.Value(adjacentId, nullptr);
        if (!adjacent) {
            return TStringBuilder() << "Invalid adjacent partition for merge: " << adjacentId;
        }
        if (auto error = TakeParent(adjacentId)) {
            return error;
        }
        if (adjacent->Status != EStatus::Active) {
            return TStringBuilder() << "Invalid adjacent partition status: " << ui32(adjacent->Status);
        }

        const auto touch = [](const TPartition& left, const TPartition& right) {
            return left.KeyRange && right.KeyRange && left.KeyRange->ToBound && right.KeyRange->FromBound
                && *left.KeyRange->ToBound == *right.KeyRange->FromBound;
        };
        const TPartition* left = partition;
        const TPartition* right = adjacent;
        if (touch(*adjacent, *partition)) {
            std::swap(left, right);
        } else if (!touch(*partition, *adjacent)) {
            return "You cannot merge non-contiguous partitions";
        }

        const auto child = merge.HasChildPartitionId() ? Ids.GetNextReservedId(merge.GetChildPartitionId()) : Ids.GetNextUnreservedId();
        if (!child) {
            return TStringBuilder() << "Merge with prescribed partition ids: " << child.error();
        }
        TMaybe<TKeyRange> range;
        if (left->KeyRange->FromBound || right->KeyRange->ToBound) {
            range = TKeyRange{.FromBound = left->KeyRange->FromBound, .ToBound = right->KeyRange->ToBound};
        }
        Add(*child, range, {id, adjacentId});
        return {};
    }

    // Splits partitions in halves until the new minimum is reached.
    TError Grow() {
        const auto& strategy = Alter.GetPQTabletConfig().GetPartitionStrategy();
        const ui32 minimum = strategy.GetMinPartitionCount();
        if (Config.GetSplitByPartitionKey()) {
            return Alter.GetPQTabletConfig().HasPartitionStrategy() && minimum > Config.GetPartitionStrategy().GetMinPartitionCount()
                ? TError("Increasing the minimum partition count is not supported for topics split by partition key")
                : TError();
        }
        size_t active = CountActive(Topic);
        if (!Alter.GetPQTabletConfig().HasPartitionStrategy() || minimum <= active) {
            return {};
        }

        const auto halve = [&](const TKeyRange& range, ui32 id) -> TError {
            if (auto error = TakeParent(id)) {
                return TStringBuilder() << "Split error: " << *error;
            }
            for (const auto& half : Halves(range, NPQ::MiddleOf(range.FromBound.GetOrElse(""), range.ToBound.GetOrElse("")))) {
                const auto child = Ids.GetNextUnreservedId();
                if (!child) {
                    return "Split error: error in reserving next partition ID";
                }
                Add(*child, half, {id});
            }
            ++active;
            return {};
        };

        const auto byParents = [](const TPartition* lhs, const TPartition* rhs) {
            return lhs->ParentPartitionIds.size() < rhs->ParentPartitionIds.size();
        };
        TTopKeeper<const TPartition*, decltype(byParents)> first(minimum - active, byParents);
        for (const auto& [_, partition] : Topic.Partitions) {
            if (partition->Status == EStatus::Active) {
                first.Insert(partition);
            }
        }
        while (!first.IsEmpty()) {
            const auto* partition = first.ExtractOne();
            if (!partition->KeyRange && Topic.Partitions.size() > 1) {
                continue; // only a single partition can have no range
            }
            if (auto error = halve(partition->KeyRange.GetOrElse(TKeyRange{}), partition->PqId)) {
                return error;
            }
        }

        // Each round splits what the round before has made.
        for (size_t begin = 0; begin < Result.PartitionsToAdd.size() && active < minimum;) {
            const size_t end = Result.PartitionsToAdd.size();
            for (; begin < end && active < minimum; ++begin) {
                const auto parent = Result.PartitionsToAdd[begin];
                if (!parent.KeyRange) {
                    return "Split error: unexpected";
                }
                if (auto error = halve(*parent.KeyRange, parent.PartitionId)) {
                    return error;
                }
            }
        }
        return Result.PartitionsToAdd.empty() ? TError("Split error: iteration produced zero new partitions") : TError();
    }

    TError CheckBoundary(const TString& boundary, const TMaybe<TKeyRange>& range) const {
        if (boundary.empty()) {
            return "Split boundary is empty";
        }
        if (Config.GetSplitByPartitionKey()) {
            return IsKeyInside(boundary, range, Topic.KeySchema)
                ? TError()
                : TError("Split boundary must be a table key strictly inside the partition");
        }
        if (range && range->FromBound && boundary <= *range->FromBound) {
            return TStringBuilder() << "Split boundary less or equals FromBound of partition: '" << HexText(TStringBuf(boundary))
                << "' <= '" << HexText(TStringBuf(*range->FromBound)) << "'";
        }
        if (range && range->ToBound && boundary >= *range->ToBound) {
            return TStringBuilder() << "Split boundary greate or equals ToBound of partition: '" << HexText(TStringBuf(boundary))
                << "' >= '" << HexText(TStringBuf(*range->ToBound))
                << "' (FromBound is '" << HexText(TStringBuf(range->FromBound.GetOrElse(""))) << "')";
        }
        return {};
    }

    // A mirrored topic can have one of the two children before the split.
    bool HasOneChild(const TSplit& split) const {
        const auto exists = CountIf(split.GetChildPartitionIds(), [&](ui32 id) { return Topic.Partitions.contains(id); });
        return split.GetCreateRootLevelSibling() && exists > 0 && size_t(exists) < split.ChildPartitionIdsSize();
    }

    TError TakeParent(ui32 id) {
        return Parents.insert(id).second
            ? TError()
            : TError(TStringBuilder() << "Partition can be involved only in one split/merge operation: " << id);
    }

    static std::array<TKeyRange, 2> Halves(const TKeyRange& range, const TString& boundary) {
        return {
            TKeyRange{.FromBound = range.FromBound, .ToBound = boundary},
            TKeyRange{.FromBound = boundary, .ToBound = range.ToBound},
        };
    }

    void Add(ui32 id, const TMaybe<TKeyRange>& range = Nothing(), const THashSet<ui32>& parents = {}) {
        Result.PartitionsToAdd.emplace_back(id, id + 1, range, parents);
    }

    const TTopicInfo& Topic;
    const NKikimrPQ::TPQTabletConfig& Config;
    const TDescription& Alter;
    TTopicInfo& Result;
    THashSet<ui32>& Parents;
    NPQ::TPartitionIndexGenerator Ids;
};

} // namespace

size_t CountActive(const TTopicInfo& topic) {
    return CountIf(topic.Partitions, [](const auto& p) { return p.second->Status == EStatus::Active; });
}

size_t CountActiveAfter(const TTopicInfo& topic, const TVector<TTopicInfo::TPartitionToAdd>& added) {
    THashSet<ui32> parents;
    for (const auto& partition : added) {
        parents.insert(partition.ParentPartitionIds.begin(), partition.ParentPartitionIds.end());
    }
    size_t count = CountActive(topic) + added.size();
    for (const ui32 id : parents) {
        const auto* old = topic.Partitions.Value(id, nullptr);
        count -= !old || old->Status == EStatus::Active; // a parent that is not old is one of the added
    }
    return count;
}

TError CheckRequest(const TDescription& alter, bool splitByKey) {
    for (const auto& set : alter.GetRootPartitionBoundaries()) {
        if (!set.HasPartition()) {
            return "Partition id for root partition bounds must be specified";
        }
        if (!set.HasKeyRange() && alter.RootPartitionBoundariesSize() > 1) {
            return "KeyRange must be specified for root partition bounds";
        }
    }
    if (alter.RootPartitionBoundariesSize()) {
        TVector<NPQ::TPartitionKeyRangeView> ranges(Reserve(alter.RootPartitionBoundariesSize()));
        for (const auto& set : alter.GetRootPartitionBoundaries()) {
            const auto& range = set.GetKeyRange();
            ranges.push_back({
                .PartitionId = set.GetPartition(),
                .FromBound = range.HasFromBound() ? MakeMaybe<TStringBuf>(range.GetFromBound()) : Nothing(),
                .ToBound = range.HasToBound() ? MakeMaybe<TStringBuf>(range.GetToBound()) : Nothing(),
            });
        }
        if (const auto valid = NPQ::ValidateKeyRangeSequence(ranges); !valid) {
            return TString(valid.error());
        }
    }
    for (const auto& split : alter.GetSplit()) {
        if (!split.HasPartition()) {
            return "Partition for split must be specified for split operation";
        }
        if (!split.HasSplitBoundary()) {
            return "SplitBoundary must be specified for split operation";
        }
        if (splitByKey && split.GetCreateRootLevelSibling()) {
            return "Root level siblings are not supported for topics split by partition key";
        }
    }
    for (const auto& merge : alter.GetMerge()) {
        if (!merge.HasPartition()) {
            return "Partition for merge must be specified for merge operation";
        }
        if (!merge.HasAdjacentPartition()) {
            return "AdjacentPartition for merge must be specified for merge operation";
        }
    }
    return {};
}

ui64 MissingPartitions(const TTopicInfo& topic, const TDescription& alter, bool splitByKey) {
    const ui64 minimum = alter.GetPQTabletConfig().GetPartitionStrategy().GetMinPartitionCount();
    const ui64 active = CountActive(topic);
    return !splitByKey && minimum > active ? minimum - active : 0;
}

TError PlanSplitMerge(const TTopicInfo& topic, const NKikimrPQ::TPQTabletConfig& config, const TDescription& alter,
    TTopicInfo& result, THashSet<ui32>& parents)
{
    return TPlanner(topic, config, alter, result, parents).Run();
}

void DivideKeySpace(TTopicInfo& topic) {
    const auto partitions = topic.GetPartitions();
    TMaybe<TString> from;
    for (size_t i = 0; i < partitions.size(); ++i) {
        TMaybe<TString> to;
        if (i + 1 < partitions.size()) {
            to = NPQ::AsKeyBound(NDataStreams::V1::RangeFromShardNumber(i, partitions.size()).End);
        }
        if (from || to) {
            partitions[i].second->KeyRange = TKeyRange{.FromBound = from, .ToBound = to};
        }
        from = to;
    }
}

} // namespace NKikimr::NSchemeShard::NTopicPartitions
