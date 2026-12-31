#pragma once

#include <ydb/core/tx/schemeshard/schemeshard_info_types.h>

#include <optional>

namespace NKikimr::NSchemeShard::NTopicPartitions {

using TPartition = TTopicTabletInfo::TTopicPartitionInfo;
using TKeyRange = TTopicTabletInfo::TKeyRange;
using TDescription = NKikimrSchemeOp::TPersQueueGroupDescription;
using TError = std::optional<TString>;

size_t CountActive(const TTopicInfo& topic);

// Active partitions after the alter: a split or merged parent stops being active.
size_t CountActiveAfter(const TTopicInfo& topic, const TVector<TTopicInfo::TPartitionToAdd>& added);

// Checks the fields of split, merge and root bounds that do not depend on the topic.
TError CheckRequest(const TDescription& alter, bool splitByKey);

// Lower bound for the number of new partitions that the minimum partition count asks for.
ui64 MissingPartitions(const TTopicInfo& topic, const TDescription& alter, bool splitByKey);

// Adds to `result` the new partitions and the changed root bounds of a topic with autopartitioning.
// `parents` gets the partitions that are split or merged.
TError PlanSplitMerge(const TTopicInfo& topic, const NKikimrPQ::TPQTabletConfig& config, const TDescription& alter,
    TTopicInfo& result, THashSet<ui32>& parents);

// Key ranges of equal size for a topic that gets autopartitioning.
void DivideKeySpace(TTopicInfo& topic);

} // namespace NKikimr::NSchemeShard::NTopicPartitions
