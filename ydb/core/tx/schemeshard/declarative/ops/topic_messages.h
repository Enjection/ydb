#pragma once

#include <ydb/core/tx/schemeshard/schemeshard__pipe_messages.h>
#include <ydb/core/tx/schemeshard/schemeshard_impl.h>

#include <ydb/core/persqueue/events/global.h>

namespace NKikimr::NSchemeShard::NPQState {

// Parts of one TEvProposeTransaction. The tablet parses them as one record: repeated fields are joined.

// The same for all tablets of the topic.
TString BuildPQConfigCommonPart(
    const TTopicInfo& pqGroup,
    const TString& topicName,
    const TString& topicPath,
    const TString& cloudId,
    const TString& folderId,
    const TString& databaseId,
    const TString& databasePath,
    const TString& monitoringProjectId);

// Sources of a changefeed topic, only at creation.
TString BuildPQBootstrapPart(const NKikimrPQ::TBootstrapConfig& bootstrapConfig);

// The whole message for one tablet. The shared parts are not copied.
TPipeMessageFragments MakePQProposeTransactionFragments(
    const TActorId& selfActorId,
    const THashMap<TShardIdx, TShardInfo>& shardInfos,
    TTxId txId,
    TTxState::ETxType txType,
    const TTopicInfo& pqGroup,
    const TRcBuf& configCommonPart,
    const TRcBuf& bootstrapPart,
    const TTopicTabletInfo& pqShard);

// Cloud ids and path of the database.
void FillDatabase(TSchemeShard& ss, NKikimrPQ::TPQTabletConfig& config);

// Messages of one operation to all tablets of its topic.
class TConfigMessages {
public:
    TConfigMessages(TSchemeShard& ss, TOperationId id, const TTxState& tx);

    TPipeMessageFragments ForTablet(const TShardIdx& shard) const;
    THolder<TEvPersQueue::TEvUpdateBalancerConfig> ForBalancer() const;

private:
    void CollectSources();
    NKikimrPQ::TBootstrapConfig SourcesOf(const TTopicTabletInfo& tablet) const;

    TSchemeShard& SS;
    const TOperationId Id;
    const TTxState& Tx;
    const TTopicInfo& Topic;
    const TPath Path;

    TRcBuf Common;
    TRcBuf Bootstrap;
    NKikimrPQ::TBootstrapConfig Sources;
    TVector<TSerializedCellVec> SourceBounds;
    bool SourcesByKey = false; // each tablet gets only the sources of its key range
};

} // namespace NKikimr::NSchemeShard::NPQState
