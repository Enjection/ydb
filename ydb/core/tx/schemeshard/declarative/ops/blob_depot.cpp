#include <ydb/core/tx/schemeshard/declarative/declared.h>

#include <ydb/core/blob_depot/events.h>
#include <ydb/core/protos/blob_depot_config.pb.h>

namespace NKikimr::NSchemeShard {

namespace {

using namespace NDecl;

constexpr ui64 MinChannels = 3;
constexpr ui64 MaxChannels = 255;

struct TApplyConfig {
    using TReply = TEvBlobDepot::TEvApplyConfigResult;

    static THolder<IEventBase> Request(TStepContext& c, const TShardIdx& shard) {
        auto& depot = *c.SS.BlobDepots.at(c.PathId());
        depot.BlobDepotShardIdx = shard;
        depot.BlobDepotTabletId = c.SS.ShardInfos.at(shard).TabletID;

        auto event = MakeHolder<TEvBlobDepot::TEvApplyConfig>(ui64(c.Id.GetTxId()));
        *event->Record.MutableConfig() = depot.Description.GetConfig();
        return event;
    }

    static TTabletId From(const TReply& reply) {
        return TTabletId(reply.Record.GetTabletId());
    }

    static EReply OnReply(TStepContext&, const TShardIdx&, const TReply&) {
        return EReply::Done;
    }
};

struct TCreateBlobDepot {
    static constexpr TPartDesc Desc{
        .Name = "TCreateBlobDepot",
        .Type = TTxState::TxCreateBlobDepot,
        .Kind = EKind::Create,
        .Target = NKikimrSchemeOp::EPathTypeBlobDepot,
    };
    using TObject = TBlobDepotInfo;
    using TSteps = TChain<
        NStep::TCreateShards,
        NStep::TAsk<TTxState::ConfigureParts, TApplyConfig>,
        NStep::TPlan<>,
        NStep::TDone>;

    static TString Name(const TTxTransaction& tx) {
        return tx.GetBlobDepot().GetName();
    }

    static void CheckTarget(const TCheckContext&, const TPath::TChecker& checks) {
        checks
            .ShardsLimit()
            .PathShardsLimit();
    }

    static TChecked<TChannelsBindings> Check(const TCheckContext& c) {
        const auto refuse = [](const TString& reason) {
            return TRefusal{NKikimrScheme::StatusInvalidParameter, reason};
        };
        const auto& profiles = c.Tx.GetBlobDepot().GetConfig().GetChannelProfiles();
        ui64 count = 0;
        for (const auto& profile : profiles) {
            if (!profile.HasCount()) {
                return refuse("missing Count field in channel profile item");
            }
            if (!profile.GetCount()) {
                return refuse("Count field can't contain zero in channel profile item");
            }
            count += profile.GetCount();
        }
        if (count < MinChannels) {
            return refuse("too few channels specified in channel profile");
        }
        if (count > MaxChannels) {
            return refuse("too many channels specified in channel profile");
        }

        TVector<TStringBuf> poolKinds;
        for (const auto& profile : profiles) {
            poolKinds.insert(poolKinds.end(), profile.GetCount(), profile.GetStoragePoolKind());
        }
        TChannelsBindings channels;
        if (!c.SS.ResolveChannelsByPoolKinds(poolKinds, c.Target.GetPathIdForDomain(), channels)) {
            return refuse("Unable to construct channel binding with the storage pool");
        }
        return channels;
    }

    static void Apply(TApplyContext& c, TChannelsBindings& channels) {
        auto depot = MakeIntrusive<TBlobDepotInfo>(1u, c.Tx.GetBlobDepot());
        depot->BlobDepotShardIdx = c.Changes.CreateShard(*c.TxState,
            TShardInfo::BlobDepotInfo(c.Id.GetTxId(), c.PathId()).WithBindedChannels(channels));
        c.Changes.Create(c.PathId(), depot);
    }
};

// Requests exist, the operations do not.
ISubOperation::TPtr NotImplemented(TOperationId id) {
    return CreateReject(id, NKikimrScheme::StatusInvalidParameter, "Alter and drop of a blob depot are not implemented");
}

} // namespace

DECL_PART_FACTORY(CreateNewBlobDepot, TCreateBlobDepot)

ISubOperation::TPtr CreateAlterBlobDepot(TOperationId id, const TTxTransaction&) {
    return NotImplemented(id);
}

ISubOperation::TPtr CreateAlterBlobDepot(TOperationId, TTxState::ETxState) {
    Y_ABORT("an alter of a blob depot is never stored");
}

ISubOperation::TPtr CreateDropBlobDepot(TOperationId id, const TTxTransaction&) {
    return NotImplemented(id);
}

ISubOperation::TPtr CreateDropBlobDepot(TOperationId, TTxState::ETxState) {
    Y_ABORT("a drop of a blob depot is never stored");
}

} // namespace NKikimr::NSchemeShard
