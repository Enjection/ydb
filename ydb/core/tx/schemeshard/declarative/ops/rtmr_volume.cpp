#include <ydb/core/tx/schemeshard/declarative/declared.h>

namespace NKikimr::NSchemeShard {

namespace {

using namespace NDecl;

TRefusal BadVolume(const TString& reason) {
    return {NKikimrScheme::StatusInvalidParameter, reason};
}

// Copies the tablets that Hive has given to the partitions. Only memory: a restart takes them from the shards.
struct TLearnTablets {
    static void Run(TStepContext& c) {
        const auto& volume = *c.SS.RtmrVolumes.at(c.PathId());
        for (const auto& shard : c.TxState.Shards) {
            volume.Partitions.at(shard.Idx)->TabletId = c.SS.ShardInfos.at(shard.Idx).TabletID;
        }
    }
};

struct TCreateRTMR {
    static constexpr TPartDesc Desc{
        .Name = "TCreateRTMR",
        .Type = TTxState::TxCreateRtmrVolume,
        .Kind = EKind::Create,
        .Target = NKikimrSchemeOp::EPathTypeRtmrVolume,
    };
    using TObject = TRtmrVolumeInfo;
    using TSteps = TChain<
        NStep::TCreateShards,
        NStep::TLocal<TTxState::ConfigureParts, TLearnTablets>,
        NStep::TPlan<>,
        NStep::TDone>;

    static TString Name(const TTxTransaction& tx) {
        return tx.GetCreateRtmrVolume().GetName();
    }

    static void CheckTarget(const TCheckContext& c, const TPath::TChecker& checks) {
        const ui64 shards = c.Tx.GetCreateRtmrVolume().PartitionsSize();
        checks
            .ShardsLimit(shards)
            .PathShardsLimit(shards);
    }

    static TChecked<TChannelsBindings> Check(const TCheckContext& c) {
        const auto& request = c.Tx.GetCreateRtmrVolume();
        if (request.GetPartitionsCount() != request.PartitionsSize()) {
            return BadVolume(TStringBuilder() << "PartitionsCount is " << request.GetPartitionsCount()
                << ", but " << request.PartitionsSize() << " partitions are given");
        }
        for (size_t i = 0; i < request.PartitionsSize(); ++i) {
            const auto& partition = request.GetPartitions(i);
            if (partition.GetTabletId()) {
                return BadVolume(TStringBuilder() << "Explicit tablet id provided for partition " << i);
            }
            if (partition.GetPartitionId().size() != sizeof(TGUID)) {
                return BadVolume(TStringBuilder() << "Invalid guid size for partition " << i);
            }
        }
        TChannelsBindings channels;
        if (!c.SS.ResolveRtmrChannels(c.Target.GetPathIdForDomain(), channels)) {
            return BadVolume("Unable to construct channel binding with the storage pool");
        }
        return channels;
    }

    static void Apply(TApplyContext& c, TChannelsBindings& channels) {
        TRtmrVolumeInfo::TPtr volume = new TRtmrVolumeInfo();
        for (const auto& partition : c.Tx.GetCreateRtmrVolume().GetPartitions()) {
            const auto shard = c.Changes.CreateShard(*c.TxState,
                TShardInfo::RtmrPartitionInfo(c.Id.GetTxId(), c.PathId()).WithBindedChannels(channels));
            TGUID guid;
            memcpy(guid.dw, partition.GetPartitionId().data(), sizeof(TGUID));
            volume->Partitions[shard] = new TRtmrPartitionInfo(guid, partition.GetBusKey(), shard);
        }
        c.Changes.Create(c.PathId(), volume);
    }
};

} // namespace

DECL_REQUEST_NAME(ESchemeOpCreateRtmrVolume, CreateRtmrVolume)
DECL_PART_FACTORY(CreateNewRTMR, TCreateRTMR)

} // namespace NKikimr::NSchemeShard
