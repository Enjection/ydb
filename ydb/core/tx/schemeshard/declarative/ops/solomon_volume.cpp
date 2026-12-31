#include <ydb/core/tx/schemeshard/declarative/declared.h>

#include <ydb/core/base/appdata.h>

namespace NKikimr::NSchemeShard {

namespace {

using namespace NDecl;

TRefusal BadVolume(const TString& reason) {
    return {NKikimrScheme::StatusInvalidParameter, reason};
}

template <class TRequest>
bool BindChannels(const TCheckContext& c, const TRequest& request, TChannelsBindings& channels) {
    const auto domainId = c.Target.GetPathIdForDomain();
    return request.HasStorageConfig()
        ? c.SS.ResolveSolomonChannels(request.GetStorageConfig(), domainId, channels)
        : c.SS.ResolveSolomonChannels(request.GetChannelProfileId(), domainId, channels);
}

TShardIdx AddPartition(TApplyContext& c, TSolomonVolumeInfo& volume, const TChannelsBindings& channels, TTabletId tabletId = InvalidTabletId) {
    auto shard = TShardInfo::SolomonPartitionInfo(c.Id.GetTxId(), c.PathId()).WithBindedChannels(channels);
    shard.TabletID = tabletId;
    const auto idx = c.Changes.CreateShard(*c.TxState, std::move(shard));
    const ui64 partitionId = volume.Partitions.size();
    volume.Partitions[idx] = new TSolomonPartitionInfo(partitionId, tabletId);
    return idx;
}

// Copies the tablets that Hive has given to the partitions. Only memory: a restart takes them from the shards.
struct TLearnTablets {
    static void Run(TStepContext& c) {
        auto& volume = *c.SS.SolomonVolumes.at(c.PathId());
        auto& partitions = volume.AlterData ? volume.AlterData->Partitions : volume.Partitions;
        for (const auto& shard : c.TxState.Shards) {
            partitions.at(shard.Idx)->TabletId = c.SS.ShardInfos.at(shard.Idx).TabletID;
        }
    }
};

struct TChangeVolume {
    using TObject = TSolomonVolumeInfo;
    using TSteps = TChain<
        NStep::TCreateShards,
        NStep::TLocal<TTxState::ConfigureParts, TLearnTablets>,
        NStep::TPlan<>,
        NStep::TDone>;
};

struct TCreateSolomon : TChangeVolume {
    static constexpr TPartDesc Desc{
        .Name = "TCreateSolomon",
        .Type = TTxState::TxCreateSolomonVolume,
        .Kind = EKind::Create,
        .Target = NKikimrSchemeOp::EPathTypeSolomonVolume,
    };

    static TString Name(const TTxTransaction& tx) {
        return tx.GetCreateSolomonVolume().GetName();
    }

    static void CheckTarget(const TCheckContext& c, const TPath::TChecker& checks) {
        const auto& request = c.Tx.GetCreateSolomonVolume();
        const ui64 shards = request.GetPartitionCount() + request.AdoptedPartitionsSize();
        checks
            .ShardsLimit(shards)
            .PathShardsLimit(shards);
    }

    static TChecked<TChannelsBindings> Check(const TCheckContext& c) {
        const auto& request = c.Tx.GetCreateSolomonVolume();
        if (request.GetPartitionCount() && request.AdoptedPartitionsSize()) {
            return BadVolume("mutable exclusive parameters PartitionCount and AdoptedPartitions are set");
        }

        TSet<ui64> tablets;
        TSet<std::pair<ui64, ui64>> owners;
        for (const auto& adopted : request.GetAdoptedPartitions()) {
            if (!tablets.insert(adopted.GetTabletId()).second) {
                return BadVolume(TStringBuilder() << "Duplicate tabletsId in AdoptedPartitions " << adopted.GetTabletId());
            }
            if (!owners.emplace(adopted.GetOwnerId(), adopted.GetShardIdx()).second) {
                return BadVolume(TStringBuilder() << "Duplicate pair owner and shard in AdoptedPartitions "
                    << adopted.GetOwnerId() << " " << adopted.GetShardIdx());
            }
        }

        TChannelsBindings channels; // adopted tablets keep their own
        if (!request.AdoptedPartitionsSize() && !BindChannels(c, request, channels)) {
            return BadVolume("Unable to construct channel binding with the storage pool");
        }
        return channels;
    }

    static void Apply(TApplyContext& c, TChannelsBindings& channels) {
        const auto& request = c.Tx.GetCreateSolomonVolume();
        TSolomonVolumeInfo::TPtr volume = new TSolomonVolumeInfo(1);
        for (ui64 i = 0; i < request.GetPartitionCount(); ++i) {
            AddPartition(c, *volume, channels);
        }
        for (const auto& adopted : request.GetAdoptedPartitions()) {
            const auto tabletId = TTabletId(adopted.GetTabletId());
            const auto shard = AddPartition(c, *volume, channels, tabletId);
            const TAdoptedShard previous{adopted.GetOwnerId(), TLocalShardIdx(adopted.GetShardIdx())};
            c.SS.AdoptedShards[shard] = previous;
            c.Changes.OnUndo([shard](TSchemeShard& ss) { ss.AdoptedShards.erase(shard); });
            c.Changes.Rows([shard, tabletId, previous](TSchemeShard& ss, NIceDb::TNiceDb& db) {
                ss.PersistAdoptedShardMapping(db, shard, tabletId, previous.PrevOwner, previous.PrevShardIdx);
            });
        }
        c.Changes.Create(c.PathId(), volume);
    }
};

struct TAlterSolomon : TChangeVolume {
    static constexpr TPartDesc Desc{
        .Name = "TAlterSolomon",
        .Type = TTxState::TxAlterSolomonVolume,
        .Kind = EKind::Alter,
        .Target = NKikimrSchemeOp::EPathTypeSolomonVolume,
    };

    static TString Name(const TTxTransaction& tx) {
        return tx.GetAlterSolomonVolume().GetName();
    }

    static void CheckTarget(const TCheckContext& c, const TPath::TChecker& checks) {
        const ui64 wanted = c.Tx.GetAlterSolomonVolume().GetPartitionCount();
        const ui64 partitions = c.SS.SolomonVolumes.at(c.Target->PathId)->Partitions.size();
        if (wanted > partitions) {
            checks
                .ShardsLimit(wanted - partitions)
                .PathShardsLimit(wanted - partitions);
        }
    }

    static TChecked<TChannelsBindings> Check(const TCheckContext& c) {
        const auto& alter = c.Tx.GetAlterSolomonVolume();
        if (!alter.HasPartitionCount() && !alter.GetUpdateChannelsBinding()) {
            return BadVolume("Empty alter");
        }
        if (alter.GetUpdateChannelsBinding() && !AppData()->FeatureFlags.GetAllowUpdateChannelsBindingOfSolomonPartitions()) {
            return TRefusal{NKikimrScheme::StatusPreconditionFailed, "Updating of channels binding is not available"};
        }
        const ui64 partitions = c.SS.SolomonVolumes.at(c.Target->PathId)->Partitions.size();
        if (alter.HasPartitionCount() && alter.GetPartitionCount() < partitions) {
            return BadVolume("solomon volume has more shards than requested");
        }
        if (alter.HasPartitionCount() && alter.GetPartitionCount() == partitions && !alter.HasStorageConfig()) {
            return TRefusal{NKikimrScheme::StatusSuccess, "solomon volume has already the same shards as requested"};
        }
        if (!alter.HasStorageConfig() && !alter.HasChannelProfileId()) {
            return BadVolume("set channel profile id, please");
        }
        TChannelsBindings channels;
        if (!BindChannels(c, alter, channels)) {
            return BadVolume("Unable to construct channel binding with the storage pool");
        }
        return channels;
    }

    static void Apply(TApplyContext& c, TChannelsBindings& channels) {
        const auto& alter = c.Tx.GetAlterSolomonVolume();
        auto& volume = c.Changes.Edit<TSolomonVolumeInfo>(c.PathId());
        volume.AlterData = volume.CreateAlter();
        if (alter.GetUpdateChannelsBinding()) {
            for (const auto& [shard, _] : volume.Partitions) {
                c.Changes.EditShard(shard).BindedChannels = channels;
                c.Changes.UseShard(*c.TxState, shard, TTxState::CreateParts);
            }
        }
        while (volume.AlterData->Partitions.size() < alter.GetPartitionCount()) {
            AddPartition(c, *volume.AlterData, channels);
        }
    }

    static void OnPlan(TStepContext& c) {
        const auto next = c.SS.SolomonVolumes.at(c.PathId())->AlterData;
        c.Changes.Replace(c.PathId(), next);
    }
};

struct TDropSolomon {
    static constexpr TPartDesc Desc{
        .Name = "TDropSolomon",
        .Type = TTxState::TxDropSolomonVolume,
        .Kind = EKind::Drop,
        .Target = NKikimrSchemeOp::EPathTypeSolomonVolume,
    };
    using TObject = TSolomonVolumeInfo;
    using TSteps = TChain<NStep::TPlan<>, NStep::TDeleteShardsAfterPlan>;

    static TChecked<> Check(const TCheckContext&) {
        return TNothing{};
    }

    static void Apply(TApplyContext& c, TNothing&) {
        for (const auto& [shard, _] : c.SS.SolomonVolumes.at(c.PathId())->Partitions) {
            c.Changes.UseShard(*c.TxState, shard, TTxState::Propose);
        }
    }
};

} // namespace

DECL_REQUEST_NAME(ESchemeOpCreateSolomonVolume, CreateSolomonVolume)
DECL_PART_FACTORY(CreateNewSolomon, TCreateSolomon)
DECL_PART_FACTORY(CreateAlterSolomon, TAlterSolomon)
DECL_PART_FACTORY(CreateDropSolomon, TDropSolomon)

} // namespace NKikimr::NSchemeShard
