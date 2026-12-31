#include <ydb/core/tx/schemeshard/declarative/declared.h>

#include <ydb/core/test_tablet/events.h>

namespace NKikimr::NSchemeShard {

namespace {

using namespace NDecl;

constexpr size_t DefaultChannelCount = 3;
constexpr ui32 MaxShardsPerRequest = 1000;

TRefusal BadSet(const TString& reason) {
    return {NKikimrScheme::StatusInvalidParameter, reason};
}

struct TInitialize {
    using TReply = NTestShard::TEvControlResponse;

    static THolder<IEventBase> Request(TStepContext& c, const TShardIdx& shard) {
        auto& set = *c.SS.TestShardSets.at(c.PathId());
        const auto tabletId = c.SS.ShardInfos.at(shard).TabletID;
        set.TestShards[shard] = tabletId;

        auto event = MakeHolder<NTestShard::TEvControlRequest>();
        event->Record.SetTabletId(ui64(tabletId));
        *event->Record.MutableInitialize() = set.CmdInitialize;
        return event;
    }

    static TTabletId From(const TReply& reply) {
        return TTabletId(reply.Record.GetTabletId());
    }

    static EReply OnReply(TStepContext&, const TShardIdx&, const TReply&) {
        return EReply::Done;
    }
};

struct TCreateTestShardSet {
    static constexpr TPartDesc Desc{
        .Name = "TCreateTestShardSet",
        .Type = TTxState::TxCreateTestShardSet,
        .Kind = EKind::Create,
        .Target = NKikimrSchemeOp::EPathTypeTestShardSet,
    };
    using TObject = TTestShardSetInfo;
    using TSteps = TChain<
        NStep::TCreateShards,
        NStep::TAsk<TTxState::ConfigureParts, TInitialize>,
        NStep::TPlan<>,
        NStep::TDone>;

    static TString Name(const TTxTransaction& tx) {
        return tx.GetCreateTestShardSet().GetName();
    }

    static std::optional<TRefusal> CheckRequest(const TCheckContext& c) {
        if (Name(c.Tx).empty()) {
            return BadSet("name must not be empty");
        }
        return std::nullopt;
    }

    static void CheckTarget(const TCheckContext& c, const TPath::TChecker& checks) {
        const ui64 shards = c.Tx.GetCreateTestShardSet().GetCount();
        checks
            .ShardsLimit(shards)
            .PathShardsLimit(shards);
    }

    static TChecked<TChannelsBindings> Check(const TCheckContext& c) {
        const auto& request = c.Tx.GetCreateTestShardSet();
        if (request.GetCount() == 0) {
            return BadSet("count must be greater than zero");
        }
        if (request.GetCount() > MaxShardsPerRequest) {
            return BadSet(TStringBuilder() << "count must be less than or equal to " << MaxShardsPerRequest);
        }
        if (!request.HasCmdInitialize()) {
            return BadSet("CmdInitialize must be specified");
        }

        const auto domainId = c.Target.GetPathIdForDomain();
        TChannelsBindings channels;
        if (request.GetStorageConfig().ChannelSize()) {
            if (!c.SS.ResolveSolomonChannels(request.GetStorageConfig(), domainId, channels)) {
                return BadSet("Unable to construct channel binding with the storage pools");
            }
            return channels;
        }

        const auto& pools = c.SS.ResolveDomainInfo(domainId)->GetStoragePools();
        if (pools.empty()) {
            return BadSet("No storage pools available in domain");
        }
        NKikimrSchemeOp::TKeyValueStorageConfig config;
        for (size_t i = 0; i < DefaultChannelCount; ++i) {
            config.AddChannel()->SetPreferredPoolKind(pools[i < pools.size() ? i : 0].GetKind());
        }
        if (!c.SS.ResolveSolomonChannels(config, domainId, channels)) {
            return BadSet("Unable to construct default channel binding");
        }
        return channels;
    }

    static void Apply(TApplyContext& c, TChannelsBindings& channels) {
        const auto& request = c.Tx.GetCreateTestShardSet();
        TTestShardSetInfo::TPtr set = new TTestShardSetInfo(1);
        set->CmdInitialize = request.GetCmdInitialize();
        for (ui32 i = 0; i < request.GetCount(); ++i) {
            const auto shard = c.Changes.CreateShard(*c.TxState,
                TShardInfo::TestShardSetInfo(c.Id.GetTxId(), c.PathId()).WithBindedChannels(channels));
            set->TestShards[shard] = InvalidTabletId;
        }
        c.Changes.Create(c.PathId(), set);
    }
};

struct TDropTestShardSet {
    static constexpr TPartDesc Desc{
        .Name = "TDropTestShardSet",
        .Type = TTxState::TxDropTestShardSet,
        .Kind = EKind::Drop,
        .Target = NKikimrSchemeOp::EPathTypeTestShardSet,
    };
    using TObject = TTestShardSetInfo;
    using TSteps = TChain<NStep::TPlan<>, NStep::TDeleteShardsAfterPlan>;

    static TChecked<> Check(const TCheckContext&) {
        return TNothing{};
    }

    static void Apply(TApplyContext& c, TNothing&) {
        for (const auto& [shard, _] : c.SS.TestShardSets.at(c.PathId())->TestShards) {
            c.Changes.UseShard(*c.TxState, shard, TTxState::Propose);
        }
    }
};

} // namespace

DECL_REQUEST_NAME(ESchemeOpCreateTestShardSet, CreateTestShardSet)
DECL_PART_FACTORY(CreateNewTestShardSet, TCreateTestShardSet)
DECL_PART_FACTORY(CreateDropTestShardSet, TDropTestShardSet)

} // namespace NKikimr::NSchemeShard
