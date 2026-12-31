#include <ydb/core/tx/schemeshard/declarative/declared.h>
#include <ydb/core/tx/schemeshard/declarative/ops/channel_profiles.h>

#include <ydb/core/base/appdata.h>
#include <ydb/core/blockstore/core/blockstore.h>

namespace NKikimr::NSchemeShard {

namespace {

using namespace NDecl;
using TVolume = TBlockStoreVolumeInfo;
using TVolumeConfig = NKikimrBlockStore::TVolumeConfig;

constexpr ui32 MaxTabletVersion = 3;

bool IsVolumeTablet(ETabletType::EType type) {
    return type == ETabletType::BlockStoreVolume || type == ETabletType::BlockStoreVolumeDirect;
}

TShardInfo NewVolumeShard(const TApplyContext& c, const TVolumeConfig& config) {
    return config.GetTabletVersion() == 3
        ? TShardInfo::BlockStoreVolumeDirectInfo(c.Id.GetTxId(), c.PathId())
        : TShardInfo::BlockStoreVolumeInfo(c.Id.GetTxId(), c.PathId());
}

TShardInfo NewPartitionShard(const TApplyContext& c, const TVolumeConfig& config) {
    switch (config.GetTabletVersion()) {
    case 3:
        return TShardInfo::BlockStorePartitionDirectInfo(c.Id.GetTxId(), c.PathId());
    case 2:
        return TShardInfo::BlockStorePartition2Info(c.Id.GetTxId(), c.PathId());
    default:
        return TShardInfo::BlockStorePartitionInfo(c.Id.GetTxId(), c.PathId());
    }
}

// The next version of a volume and the channels of its tablets.
struct TNextVolume {
    TVolume::TPtr Volume;
    TChannelsBindings PartitionChannels;
    TChannelsBindings VolumeChannels;
};

std::optional<TRefusal> BindChannels(const TCheckContext& c, TNextVolume& next) {
    const auto& config = next.Volume->VolumeConfig;
    if (next.Volume->DefaultPartitionCount) {
        if (auto refusal = CheckProfileCount(config.GetExplicitChannelProfiles())) {
            return refusal;
        }
        if (!BindProfiles(c, config.GetExplicitChannelProfiles(), next.PartitionChannels)) {
            return BadParameter("Unable to construct channel binding for partition with the storage pool");
        }
    }

    const auto& profiles = config.GetVolumeExplicitChannelProfiles();
    if (profiles.empty()) {
        if (!c.SS.ResolveTabletChannels(0, c.Target.GetPathIdForDomain(), next.VolumeChannels)) {
            return BadParameter("Unable to construct channel binding for volume with the profile");
        }
    } else if (ui32(profiles.size()) != TVolume::NumVolumeTabletChannels) {
        return BadParameter(Sprintf("Wrong number of channels %u , should be %lu", ui32(profiles.size()), TVolume::NumVolumeTabletChannels));
    } else if (!BindProfiles(c, profiles, next.VolumeChannels)) {
        return BadParameter("Unable to construct channel binding for volume with the storage pool");
    }
    return std::nullopt;
}

std::optional<TRefusal> CheckSpace(const TCheckContext& c, const TVolume& next, const TVolumeSpace& old) {
    TString error;
    if (!c.SS.PathsById.at(c.Target.GetPathIdForDomain())->CheckVolumeSpaceChange(next.GetVolumeSpace(), old, error)) {
        return TRefusal{NKikimrScheme::StatusPreconditionFailed, error};
    }
    return std::nullopt;
}

// Creates the partitions that only the next version has.
void AddPartitions(TApplyContext& c, TVolume& volume, const TChannelsBindings& channels) {
    const auto& next = *volume.AlterData;
    for (ui32 id = volume.DefaultPartitionCount; id < next.DefaultPartitionCount; ++id) {
        const auto shard = c.Changes.CreateShard(*c.TxState, NewPartitionShard(c, next.VolumeConfig).WithBindedChannels(channels));
        TBlockStorePartitionInfo::TPtr partition = new TBlockStorePartitionInfo();
        partition->PartitionId = id;
        partition->AlterVersion = next.AlterVersion;
        volume.Shards[shard] = partition;
        c.Changes.Rows([pathId = c.PathId(), shard, partition](TSchemeShard& ss, NIceDb::TNiceDb& db) {
            ss.PersistBlockStorePartition(db, pathId, partition->PartitionId, shard, partition->AlterVersion);
        });
    }
}

// A tablet goes through Hive only if its channels change.
void UpdateShard(TApplyContext& c, const TShardIdx& shard, const TChannelsBindings& channels) {
    auto& bound = c.Changes.EditShard(shard).BindedChannels;
    auto step = TTxState::ConfigureParts;
    for (size_t i = 0; i < channels.size(); ++i) {
        if (i >= bound.size()) {
            bound.push_back(channels[i]);
        } else if (bound[i].SerializeAsString() != channels[i].SerializeAsString()) {
            bound[i] = channels[i];
        } else {
            continue;
        }
        step = TTxState::CreateParts;
    }
    c.Changes.UseShard(*c.TxState, shard, step);
}

struct TSetConfig {
    using TReply = TEvBlockStore::TEvUpdateVolumeConfigResponse;

    static bool Asks(TStepContext& c, const TShardIdx& shard) {
        return IsVolumeTablet(c.SS.ShardInfos.at(shard).TabletType);
    }

    static THolder<IEventBase> Request(TStepContext& c, const TShardIdx& shard) {
        auto& volume = *c.SS.BlockStoreVolumes.at(c.PathId());
        auto& next = *volume.AlterData;
        next.VolumeShardIdx = shard;
        next.VolumeTabletId = c.SS.ShardInfos.at(shard).TabletID;
        volume.VolumeTabletId = next.VolumeTabletId;

        auto event = MakeHolder<TEvBlockStore::TEvUpdateVolumeConfig>();
        event->Record.SetTxId(ui64(c.Id.GetTxId()));
        *event->Record.MutableVolumeConfig() = next.VolumeConfig;
        event->Record.MutableVolumeConfig()->SetVersion(next.AlterVersion);
        for (const auto& [idx, partition] : volume.Shards) {
            auto& info = *event->Record.AddPartitions();
            info.SetPartitionId(partition->PartitionId);
            info.SetTabletId(ui64(c.SS.ShardInfos.at(idx).TabletID));
        }
        return event;
    }

    static TTabletId From(const TReply& reply) {
        return TTabletId(reply.Record.GetOrigin());
    }

    static EReply OnReply(TStepContext&, const TShardIdx&, const TReply& reply) {
        switch (reply.Record.GetStatus()) {
        case NKikimrBlockStore::OK:
            return EReply::Done;
        case NKikimrBlockStore::ERROR_UPDATE_IN_PROGRESS:
            return EReply::Wait;
        default:
            return EReply::Stop;
        }
    }
};

// Create and alter: a new volume is an empty one with a pending alter.
struct TChangeVolume {
    using TObject = TVolume;
    using TSteps = TChain<
        NStep::TCreateShards,
        NStep::TAsk<TTxState::ConfigureParts, TSetConfig>,
        NStep::TPlan<>,
        NStep::TDone>;

    // More space is taken in Propose, less space is given back here.
    static void OnPlan(TStepContext& c) {
        auto& volume = c.Changes.Edit<TVolume>(c.PathId());
        const auto oldSpace = volume.GetVolumeSpace();
        volume.FinishAlter();
        c.Changes.EditDomainPath(c.PathId()).ChangeVolumeSpaceCommit(volume.GetVolumeSpace(), oldSpace);
    }
};

struct TCreateBlockStoreVolume : TChangeVolume {
    static constexpr TPartDesc Desc{
        .Name = "TCreateBlockStoreVolume",
        .Type = TTxState::TxCreateBlockStoreVolume,
        .Kind = EKind::Create,
        .Target = NKikimrSchemeOp::EPathTypeBlockStoreVolume,
    };

    static TString Name(const TTxTransaction& tx) {
        return tx.GetCreateBlockStoreVolume().GetName();
    }

    static void CheckTarget(const TCheckContext& c, const TPath::TChecker& checks) {
        const ui64 shards = 1 + TVolume::CalculateDefaultPartitionCount(c.Tx.GetCreateBlockStoreVolume().GetVolumeConfig());
        checks
            .ShardsLimit(shards)
            .PathShardsLimit(shards);
    }

    static TChecked<TNextVolume> Check(const TCheckContext& c) {
        const auto& config = c.Tx.GetCreateBlockStoreVolume().GetVolumeConfig();
        if (!config.HasBlockSize()) {
            return TRefusal{NKikimrScheme::StatusSchemeError, "Block size is required"};
        }
        if (config.GetPartitions().empty()) {
            return TRefusal{NKikimrScheme::StatusSchemeError, "Invalid number of partitions specified: 0"};
        }
        if (config.HasVersion()) {
            return TRefusal{NKikimrScheme::StatusSchemeError, "Setting version is not allowed"};
        }
        if (config.GetTabletVersion() > MaxTabletVersion) {
            return BadParameter(TStringBuilder() << "Unknown tablet version: " << config.GetTabletVersion());
        }

        TNextVolume next{.Volume = new TVolume()};
        next.Volume->AlterVersion = 1;
        next.Volume->VolumeConfig = config;
        next.Volume->DefaultPartitionCount = TVolume::CalculateDefaultPartitionCount(config);
        if (auto refusal = BindChannels(c, next)) {
            return *refusal;
        }
        if (auto refusal = CheckSpace(c, *next.Volume, {})) {
            return *refusal;
        }
        return next;
    }

    static void Apply(TApplyContext& c, TNextVolume& next) {
        TVolume::TPtr volume = new TVolume();
        volume->AlterData = next.Volume;
        AddPartitions(c, *volume, next.PartitionChannels);
        next.Volume->VolumeShardIdx = c.Changes.CreateShard(*c.TxState,
            NewVolumeShard(c, next.Volume->VolumeConfig).WithBindedChannels(next.VolumeChannels));
        c.Changes.Create(c.PathId(), volume);
        c.Changes.EditDomainPath(c.PathId()).ChangeVolumeSpaceBegin(volume->GetVolumeSpace(), {});
    }
};

struct TAlterBlockStoreVolume : TChangeVolume {
    static constexpr TPartDesc Desc{
        .Name = "TAlterBlockStoreVolume",
        .Type = TTxState::TxAlterBlockStoreVolume,
        .Kind = EKind::Alter,
        .Target = NKikimrSchemeOp::EPathTypeBlockStoreVolume,
    };

    static void Resolve(TCheckContext& c) {
        const auto& alter = c.Tx.GetAlterBlockStoreVolume();
        c.ResolveTarget(alter.HasPathId(), alter.GetPathId(), alter.GetName());
    }

    static std::optional<TRefusal> CheckRequest(const TCheckContext& c) {
        const auto& alter = c.Tx.GetAlterBlockStoreVolume();
        if (!alter.HasName() && !alter.HasPathId()) {
            return BadParameter("Neither volume name nor pathId are present in BlockStoreVolume");
        }
        return std::nullopt;
    }

    static std::optional<TRefusal> CheckOwnedFields(const NKikimrSchemeOp::TBlockStoreVolumeDescription& request, const TVolumeConfig& old) {
        if (request.PartitionsSize() || request.HasVolumeTabletId() || request.HasAlterVersion()) {
            return BadParameter("Setting schemeshard owned properties is not allowed");
        }
        if (request.HasMountToken()) {
            return BadParameter("Changing mount token must be done with an assign operation");
        }
        if (!request.HasVolumeConfig()) {
            return BadParameter("Missing changes to volume config");
        }
        const auto& alter = request.GetVolumeConfig();
        if (alter.HasBlockSize()) {
            return BadParameter("Cannot change block size after creation");
        }
        if (alter.HasStripeSize()) {
            return BadParameter("Cannot change stripe size after creation");
        }
        if (old.GetStorageMediaKind() && alter.HasStorageMediaKind()) { // zero is the default kind, the same as none
            return BadParameter(TStringBuilder() << "Cannot change media kind after creation"
                << ", current media kind: " << old.GetStorageMediaKind()
                << ", attempted to change to: " << alter.GetStorageMediaKind());
        }
        if (alter.HasTabletVersion()) {
            return BadParameter("Cannot change tablet version after creation");
        }
        return std::nullopt;
    }

    static std::optional<TRefusal> CheckPartitions(const TVolumeConfig& old, const TVolumeConfig& alter) {
        if (alter.GetPartitions().empty()) {
            return std::nullopt;
        }
        if (alter.PartitionsSize() < old.PartitionsSize()) {
            return BadParameter("Cannot reduce the number of partitions");
        }
        for (ui32 i = 0; i < old.PartitionsSize(); ++i) {
            const auto& was = old.GetPartitions(i);
            const auto& wanted = alter.GetPartitions(i);
            if (wanted.GetBlockCount() < was.GetBlockCount() && !old.GetSizeDecreaseAllowed()) {
                return BadParameter("Decreasing block count is not allowed");
            }
            if (wanted.GetType() != was.GetType()) {
                return BadParameter("partition type can't be changed");
            }
        }
        return std::nullopt;
    }

    // A list in the alter replaces the old one, other fields are merged.
    static TVolumeConfig Merge(const TVolumeConfig& old, const TVolumeConfig& alter) {
        TVolumeConfig result = old;
        if (alter.PartitionsSize()) {
            result.ClearPartitions();
        }
        if (alter.ExplicitChannelProfilesSize()) {
            result.ClearExplicitChannelProfiles();
        }
        if (alter.VolumeExplicitChannelProfilesSize()) {
            result.ClearVolumeExplicitChannelProfiles();
        }
        if (alter.TagsSize()) {
            result.ClearTags();
        }
        result.MergeFrom(alter);
        result.ClearSizeDecreaseAllowed();
        result.ClearPoolKindChangeAllowed();
        return result;
    }

    static TChecked<TNextVolume> Check(const TCheckContext& c) {
        const auto& volume = *c.SS.BlockStoreVolumes.at(c.Target->PathId);
        const auto& old = volume.VolumeConfig;
        const auto& alter = c.Tx.GetAlterBlockStoreVolume().GetVolumeConfig();
        if (auto refusal = CheckOwnedFields(c.Tx.GetAlterBlockStoreVolume(), old)) {
            return *refusal;
        }
        if (volume.AlterData) {
            return TRefusal{NKikimrScheme::StatusMultipleModifications, "There's another alter in flight"};
        }

        TNextVolume next{.Volume = new TVolume()};
        next.Volume->VolumeConfig = Merge(old, alter);
        next.Volume->DefaultPartitionCount = TVolume::CalculateDefaultPartitionCount(next.Volume->VolumeConfig);
        if (next.Volume->DefaultPartitionCount) {
            if (auto refusal = CheckProfileChange(old, alter)) {
                return *refusal;
            }
        }
        if (auto refusal = BindChannels(c, next)) {
            return *refusal;
        }
        if (auto refusal = CheckPartitions(old, alter)) {
            return *refusal;
        }
        if (alter.HasVersion() && alter.GetVersion() != volume.AlterVersion) {
            return TRefusal{NKikimrScheme::StatusPreconditionFailed, "Wrong version in VolumeConfig"};
        }
        if (alter.HasFillGeneration() && alter.GetFillGeneration() != old.GetFillGeneration()) {
            return TRefusal{NKikimrScheme::StatusPreconditionFailed, "Wrong FillGeneration in VolumeConfig"};
        }

        const ui64 newShards = next.Volume->DefaultPartitionCount - volume.DefaultPartitionCount;
        const auto checks = c.Target.Check();
        checks
            .ShardsLimit(newShards)
            .PathShardsLimit(newShards);
        if (!checks) {
            return TRefusal::From(checks);
        }
        if (auto refusal = CheckSpace(c, *next.Volume, volume.GetVolumeSpace())) {
            return *refusal;
        }
        return next;
    }

    static void Apply(TApplyContext& c, TNextVolume& next) {
        auto& volume = c.Changes.Edit<TVolume>(c.PathId());
        const auto oldSpace = volume.GetVolumeSpace();
        volume.PrepareAlter(next.Volume);
        c.Changes.EditDomainPath(c.PathId()).ChangeVolumeSpaceBegin(volume.GetVolumeSpace(), oldSpace);

        for (const auto& [shard, _] : volume.Shards) {
            const bool unknown = c.SS.ShardInfos.at(shard).BindedChannels.empty(); // stays as it is
            UpdateShard(c, shard, unknown ? TChannelsBindings() : next.PartitionChannels);
        }
        AddPartitions(c, volume, next.PartitionChannels);
        UpdateShard(c, volume.VolumeShardIdx, next.VolumeChannels);
    }
};

struct TDropBlockStoreVolume {
    static constexpr TPartDesc Desc{
        .Name = "TDropBlockStoreVolume",
        .Type = TTxState::TxDropBlockStoreVolume,
        .Kind = EKind::Drop,
        .Target = NKikimrSchemeOp::EPathTypeBlockStoreVolume,
    };
    using TObject = TVolume;
    // The part ends at its plan step, Done is not stored.
    using TSteps = TChain<NStep::TDeleteShards, NStep::TPlan<>>;
    using TRateLimiter = std::optional<TTokenBucket>;

    // Attributes of the database limit the rate of drops. Returns the limiter after this drop.
    static TChecked<TRateLimiter> TakeToken(const TCheckContext& c) {
        const auto& attrs = c.SS.PathsById.at(c.Target.GetPathIdForDomain())->UserAttrs->Attrs;
        const auto read = [&](const TString& name) {
            const auto it = attrs.find(name);
            double value = 0;
            return it != attrs.end() && TryFromString(it->second, value) ? value : 0;
        };
        const double rate = read("drop_blockstore_volume_rate_limiter_rate");
        const double capacity = read("drop_blockstore_volume_rate_limiter_capacity");
        if (rate <= 0 || capacity <= 0) {
            return TRateLimiter();
        }

        auto limiter = c.SS.DropBlockStoreVolumeRateLimiter;
        limiter.SetRate(rate);
        limiter.SetCapacity(capacity);
        limiter.Fill(AppData()->TimeProvider->Now());
        if (limiter.Available() < 1.0) {
            return TRefusal{NKikimrScheme::StatusNotAvailable, "Too many requests"};
        }
        limiter.Take(1.0);
        return TRateLimiter(limiter);
    }

    static TChecked<TRateLimiter> Check(const TCheckContext& c) {
        const auto& config = c.SS.BlockStoreVolumes.at(c.Target->PathId)->VolumeConfig;
        const ui64 proposed = c.Tx.GetDropBlockStoreVolume().GetFillGeneration();
        if (proposed && config.GetIsFillFinished()) {
            return TRefusal{NKikimrScheme::StatusSuccess, "Filling is finished, deletion is no-op"};
        }
        if (proposed && proposed < config.GetFillGeneration()) {
            return TRefusal{NKikimrScheme::StatusSuccess, TStringBuilder() << "Proposed fill generation "
                << "is less than fill generation of the volume: " << proposed << " < " << config.GetFillGeneration()};
        }
        return TakeToken(c);
    }

    static void Apply(TApplyContext& c, TRateLimiter& limiter) {
        if (limiter) {
            c.Changes.OnUndo([old = c.SS.DropBlockStoreVolumeRateLimiter](TSchemeShard& ss) {
                ss.DropBlockStoreVolumeRateLimiter = old;
            });
            c.SS.DropBlockStoreVolumeRateLimiter = *limiter;
        }
        const auto& volume = *c.SS.BlockStoreVolumes.at(c.PathId());
        c.Changes.UseShard(*c.TxState, volume.VolumeShardIdx, TTxState::DeleteParts);
        for (const auto& [shard, _] : volume.Shards) {
            c.Changes.UseShard(*c.TxState, shard, TTxState::DeleteParts);
        }
    }

    static void OnPlan(TStepContext& c) {
        for (const auto& shard : c.TxState.Shards) { // KIKIMR-13173
            c.Operation.OnComplete.DeleteShard(shard.Idx);
        }
        c.Changes.EditDomainPath(c.PathId()).ChangeVolumeSpaceCommit({}, c.SS.BlockStoreVolumes.at(c.PathId())->GetVolumeSpace());
    }
};

} // namespace

DECL_REQUEST_NAME(ESchemeOpCreateBlockStoreVolume, CreateBlockStoreVolume)
DECL_PART_FACTORY(CreateNewBSV, TCreateBlockStoreVolume)
DECL_PART_FACTORY(CreateAlterBSV, TAlterBlockStoreVolume)
DECL_PART_FACTORY(CreateDropBSV, TDropBlockStoreVolume)

} // namespace NKikimr::NSchemeShard
