#include "topic_messages.h"

#include <ydb/core/persqueue/writer/source_id_encoding.h>
#include <ydb/core/protos/pqdata_transaction.pb.h>
#include <ydb/core/scheme/scheme_tablecell.h>

namespace NKikimr::NSchemeShard::NPQState {

namespace {

// Partitions, before and after an alter, in the two protocols that list them.
template <class TProto>
void FillGraph(TProto& proto, const TTopicTabletInfo::TTopicPartitionInfo& partition) {
    proto.SetCreateVersion(partition.CreateVersion);
    if (partition.KeyRange) {
        partition.KeyRange->SerializeToProto(*proto.MutableKeyRange());
    }
    proto.SetStatus(partition.Status);
    proto.MutableParentPartitionIds()->Assign(partition.ParentPartitionIds.begin(), partition.ParentPartitionIds.end());
    proto.MutableChildPartitionIds()->Assign(partition.ChildPartitionIds.begin(), partition.ChildPartitionIds.end());
    if (partition.CreationTimestamp) {
        proto.SetCreationTimestampSeconds(partition.CreationTimestamp.Seconds());
    }
}

void FillPartition(NKikimrPQ::TPQTabletConfig::TPartition& proto, const TTopicTabletInfo::TTopicPartitionInfo& partition, ui64 tabletId) {
    proto.SetPartitionId(partition.PqId);
    proto.SetTabletId(tabletId);
    FillGraph(proto, partition);
}

const TTopicInfo& Newest(const TTopicInfo& topic) {
    return topic.AlterData ? *topic.AlterData : topic;
}

NKikimrPQ::TPQTabletConfig NewestConfig(const TTopicInfo& topic) {
    return topic.AlterData && !topic.AlterData->TabletConfig.empty()
        ? topic.AlterData->GetTabletConfig()
        : topic.GetTabletConfig();
}

// The partitions of a tablet, their children with all parents, and all ancestors.
THashSet<ui32> LinkedPartitions(const TTopicInfo& topic, const TTopicTabletInfo& tablet) {
    THashSet<ui32> linked;
    THashSet<ui32> visited;
    TVector<ui32> queue;
    for (const auto& partition : tablet.Partitions) {
        linked.insert(partition->PqId);
        linked.insert(partition->ParentPartitionIds.begin(), partition->ParentPartitionIds.end());
        linked.insert(partition->ChildPartitionIds.begin(), partition->ChildPartitionIds.end());
        for (const ui32 child : partition->ChildPartitionIds) {
            if (const auto* info = topic.Partitions.FindPtr(child)) {
                linked.insert((*info)->ParentPartitionIds.begin(), (*info)->ParentPartitionIds.end());
            }
        }
        queue.push_back(partition->PqId);
    }
    while (!queue.empty()) {
        const ui32 id = queue.back();
        queue.pop_back();
        const auto* info = topic.Partitions.FindPtr(id);
        if (info && visited.insert(id).second) {
            linked.insert(id);
            queue.insert(queue.end(), (*info)->ParentPartitionIds.begin(), (*info)->ParentPartitionIds.end());
        }
    }
    return linked;
}

TSerializedCellVec MakeFullKeyBound(const TString& bound, size_t keySize) {
    TVector<TCell> cells;
    Y_ABORT_UNLESS(TSerializedCellVec::TryParseCells(bound, cells));
    cells.resize(keySize);
    return TSerializedCellVec(cells);
}

} // namespace

TString BuildPQConfigCommonPart(
    const TTopicInfo& pqGroup,
    const TString& topicName,
    const TString& topicPath,
    const TString& cloudId,
    const TString& folderId,
    const TString& databaseId,
    const TString& databasePath,
    const TString& monitoringProjectId)
{
    NKikimrPQ::TEvProposeTransaction record;
    auto& config = *record.MutableConfig()->MutableTabletConfig();
    config = NewestConfig(pqGroup);
    config.SetTopicName(topicName);
    config.SetTopicPath(topicPath);
    config.MutablePartitionConfig()->SetTotalPartitions(Newest(pqGroup).TotalGroupCount);
    config.SetYcCloudId(cloudId);
    config.SetYcFolderId(folderId);
    config.SetYdbDatabaseId(databaseId);
    config.SetYdbDatabasePath(databasePath);
    config.SetMonitoringProjectId(monitoringProjectId);
    if (pqGroup.AlterData) {
        config.SetVersion(pqGroup.AlterData->AlterVersion);
    }
    return record.SerializeAsString();
}

TString BuildPQBootstrapPart(const NKikimrPQ::TBootstrapConfig& bootstrapConfig) {
    NKikimrPQ::TEvProposeTransaction record;
    *record.MutableConfig()->MutableBootstrapConfig() = bootstrapConfig;
    return record.SerializeAsString();
}

TPipeMessageFragments MakePQProposeTransactionFragments(
    const TActorId& selfActorId,
    const THashMap<TShardIdx, TShardInfo>& shardInfos,
    TTxId txId,
    TTxState::ETxType txType,
    const TTopicInfo& pqGroup,
    const TRcBuf& configCommonPart,
    const TRcBuf& bootstrapPart,
    const TTopicTabletInfo& pqShard)
{
    NKikimrPQ::TEvProposeTransaction own;
    auto& config = *own.MutableConfig()->MutableTabletConfig();
    for (const auto& partition : pqShard.Partitions) {
        config.AddPartitionIds(partition->PqId);
        FillPartition(*config.AddPartitions(), *partition, 0);
    }
    for (const ui32 id : LinkedPartitions(pqGroup, pqShard)) {
        if (const auto* info = pqGroup.Partitions.FindPtr(id)) {
            FillPartition(*config.AddAllPartitions(), **info, ui64(shardInfos.at((*info)->ShardIdx).TabletID));
        }
    }

    NKikimrPQ::TEvProposeTransaction tail;
    tail.SetTxId(ui64(txId));
    ActorIdToProto(selfActorId, tail.MutableSourceActor());

    TPipeMessageFragments fragments;
    fragments.Items.reserve(4);
    fragments.Items.push_back(configCommonPart);
    fragments.Items.push_back(MakePipeMessageFragment(own.SerializeAsString()));
    if (!bootstrapPart.empty()) {
        Y_ABORT_UNLESS(txType == TTxState::TxCreatePQGroup);
        fragments.Items.push_back(bootstrapPart);
    }
    fragments.Items.push_back(MakePipeMessageFragment(tail.SerializeAsString()));
    return fragments;
}

void FillDatabase(TSchemeShard& ss, NKikimrPQ::TPQTabletConfig& config) {
    const auto& attrs = ss.PathsById.at(ss.RootPathId())->UserAttrs->Attrs;
    if (const auto it = attrs.find("cloud_id"); it != attrs.end()) {
        config.SetYcCloudId(it->second);
    }
    if (const auto it = attrs.find("folder_id"); it != attrs.end()) {
        config.SetYcFolderId(it->second);
    }
    if (const auto it = attrs.find("database_id"); it != attrs.end()) {
        config.SetYdbDatabaseId(it->second);
    }
    if (const auto it = attrs.find(ATTR_MONITORING_PROJECT_ID); it != attrs.end()) {
        config.SetMonitoringProjectId(it->second);
    }
    config.SetYdbDatabasePath(TPath::Init(ss.RootPathId(), &ss).PathString());
}

TConfigMessages::TConfigMessages(TSchemeShard& ss, TOperationId id, const TTxState& tx)
    : SS(ss)
    , Id(id)
    , Tx(tx)
    , Topic(*ss.Topics.at(tx.TargetPathId))
    , Path(TPath::Init(tx.TargetPathId, &ss))
{
    NKikimrPQ::TPQTabletConfig database;
    FillDatabase(ss, database);
    Common = MakePipeMessageFragment(BuildPQConfigCommonPart(Topic, Path->Name, Path.PathString(), database.GetYcCloudId(),
        database.GetYcFolderId(), database.GetYdbDatabaseId(), database.GetYdbDatabasePath(), database.GetMonitoringProjectId()));

    if (tx.TxType == TTxState::TxCreatePQGroup && Path.Parent().IsCdcStream()) {
        CollectSources();
    }
    if (!SourcesByKey && Sources.ByteSizeLong() > 0) {
        Bootstrap = MakePipeMessageFragment(BuildPQBootstrapPart(Sources));
    }
}

// The DataShards of the table write to the topic. Only a topic partitioned by the table key gets their key ranges.
void TConfigMessages::CollectSources() {
    const auto stream = SS.CdcStreams.Value(Path.Parent()->PathId, nullptr);
    if (stream) {
        const auto& newest = stream->AlterData ? *stream->AlterData : *stream;
        SourcesByKey = newest.PartitioningMode == NKikimrSchemeOp::ECdcStreamPartitioningModeKeyRange;
    }

    const auto table = SS.Tables.at(Path.Parent().Parent()->PathId);
    const auto& partitions = table->GetPartitions();
    for (size_t i = 0; i < partitions.size(); ++i) {
        auto& source = *Sources.AddExplicitMessageGroups();
        source.SetId(NPQ::NSourceIdEncoding::EncodeSimple(ToString(SS.ShardInfos.at(partitions[i]->ShardIdx).TabletID)));
        if (!SourcesByKey) {
            continue;
        }
        if (i > 0) {
            source.MutableKeyRange()->SetFromBound(SourceBounds.back().GetBuffer());
        }
        if (i + 1 < partitions.size()) {
            SourceBounds.push_back(MakeFullKeyBound(partitions[i]->EndOfRange, Newest(Topic).KeySchema.size()));
            source.MutableKeyRange()->SetToBound(SourceBounds.back().GetBuffer());
        }
    }
}

NKikimrPQ::TBootstrapConfig TConfigMessages::SourcesOf(const TTopicTabletInfo& tablet) const {
    const auto& types = Newest(Topic).KeySchema;
    const auto less = [&](const TSerializedCellVec& lhs, const TSerializedCellVec& rhs) {
        return CompareTypedCellVectors(lhs.GetCells().data(), rhs.GetCells().data(), types.data(), types.size()) < 0;
    };

    TSet<size_t> sources;
    for (const auto& partition : tablet.Partitions) {
        auto first = SourceBounds.begin();
        auto last = SourceBounds.end();
        if (partition->KeyRange && partition->KeyRange->FromBound) {
            first = UpperBound(first, last, MakeFullKeyBound(*partition->KeyRange->FromBound, types.size()), less);
        }
        if (partition->KeyRange && partition->KeyRange->ToBound) {
            last = LowerBound(SourceBounds.begin(), last, MakeFullKeyBound(*partition->KeyRange->ToBound, types.size()), less);
        }
        for (size_t i = first - SourceBounds.begin(); i <= size_t(last - SourceBounds.begin()); ++i) {
            sources.insert(i);
        }
    }

    NKikimrPQ::TBootstrapConfig result;
    for (const size_t i : sources) {
        *result.AddExplicitMessageGroups() = Sources.GetExplicitMessageGroups(i);
    }
    return result;
}

TPipeMessageFragments TConfigMessages::ForTablet(const TShardIdx& shard) const {
    const auto& tablet = *Topic.Shards.at(shard);
    return MakePQProposeTransactionFragments(SS.SelfId(), SS.ShardInfos, Id.GetTxId(), Tx.TxType, Topic, Common,
        SourcesByKey ? MakePipeMessageFragment(BuildPQBootstrapPart(SourcesOf(tablet))) : Bootstrap, tablet);
}

THolder<TEvPersQueue::TEvUpdateBalancerConfig> TConfigMessages::ForBalancer() const {
    const auto& alter = *Topic.AlterData;
    auto event = MakeHolder<TEvPersQueue::TEvUpdateBalancerConfig>();
    auto& record = event->Record;
    record.SetTxId(ui64(Id.GetTxId()));
    *record.MutableTabletConfig() = NewestConfig(Topic);
    record.SetTopicName(Path->Name);
    record.SetPathId(Path->PathId.LocalPathId);
    record.SetPath(Path.PathString());
    record.SetPartitionPerTablet(alter.MaxPartsPerTablet);
    record.SetSchemeShardId(SS.TabletID());
    record.SetTotalGroupCount(alter.TotalGroupCount);
    record.SetNextPartitionId(alter.NextPartitionId);
    record.SetVersion(alter.AlterVersion);

    for (const auto& [shard, tablet] : Topic.Shards) {
        const auto tabletId = ui64(SS.ShardInfos.at(shard).TabletID);
        auto& proto = *record.AddTablets();
        proto.SetTabletId(tabletId);
        proto.SetOwner(SS.TabletID());
        proto.SetIdx(ui64(shard.GetLocalId()));
        for (const auto& partition : tablet->Partitions) {
            auto& info = *record.AddPartitions();
            info.SetPartition(partition->PqId);
            info.SetTabletId(tabletId);
            info.SetGroup(partition->GroupId);
            FillGraph(info, *partition);
        }
    }

    if (const ui64 domainId = SS.ResolvePathIdForDomain(Path->PathId).LocalPathId) {
        record.SetSubDomainPathId(domainId);
    }
    return event;
}

} // namespace NKikimr::NSchemeShard::NPQState
