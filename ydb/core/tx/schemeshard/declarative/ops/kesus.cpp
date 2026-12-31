#include <ydb/core/tx/schemeshard/declarative/declared.h>

#include <ydb/core/kesus/tablet/events.h>

namespace NKikimr::NSchemeShard {

namespace {

using namespace NDecl;

struct TSetConfig {
    using TReply = NKesus::TEvKesus::TEvSetConfigResult;

    static THolder<IEventBase> Request(TStepContext& c, const TShardIdx& shard) {
        auto& kesus = *c.SS.KesusInfos.at(c.PathId());
        kesus.KesusShardIdx = shard;
        kesus.KesusTabletId = c.SS.ShardInfos.at(shard).TabletID;

        const auto path = c.Target.PathString();
        auto event = kesus.AlterConfig
            ? MakeHolder<NKesus::TEvKesus::TEvSetConfig>(ui64(c.Id.GetTxId()), *kesus.AlterConfig, kesus.AlterVersion)
            : MakeHolder<NKesus::TEvKesus::TEvSetConfig>(ui64(c.Id.GetTxId()), kesus.Config, kesus.Version);
        event->Record.MutableConfig()->set_path(path); // TODO: remove legacy field eventually
        event->Record.SetPath(path);
        return event;
    }

    static TTabletId From(const TReply& reply) {
        return TTabletId(reply.Record.GetTabletId());
    }

    static EReply OnReply(TStepContext&, const TShardIdx&, const TReply& reply) {
        return reply.Record.GetError().GetStatus() == Ydb::StatusIds::SUCCESS ? EReply::Done : EReply::Stop;
    }
};

struct TCreateKesus {
    static constexpr TPartDesc Desc{
        .Name = "TCreateKesus",
        .Type = TTxState::TxCreateKesus,
        .Kind = EKind::Create,
        .Target = NKikimrSchemeOp::EPathTypeKesus,
    };
    using TObject = TKesusInfo;
    using TSteps = TChain<
        NStep::TCreateShards,
        NStep::TAsk<TTxState::ConfigureParts, TSetConfig>,
        NStep::TPlan<>,
        NStep::TDone>;

    static TString Name(const TTxTransaction& tx) {
        return tx.GetKesus().GetName();
    }

    static void CheckTarget(const TCheckContext&, const TPath::TChecker& checks) {
        checks
            .ShardsLimit()
            .PathShardsLimit();
    }

    static TChecked<TChannelsBindings> Check(const TCheckContext& c) {
        if (!c.Tx.GetKesus().GetConfig().path().empty()) {
            return TRefusal{NKikimrScheme::StatusInvalidParameter, "Setting path is not allowed"};
        }
        TChannelsBindings channels;
        if (!c.SS.ResolveTabletChannels(0, c.Target.GetPathIdForDomain(), channels)) {
            return TRefusal{NKikimrScheme::StatusInvalidParameter,
                "Unable to construct channel binding for coordination node with the storage pool"};
        }
        return channels;
    }

    static void Apply(TApplyContext& c, TChannelsBindings& channels) {
        TKesusInfo::TPtr kesus = new TKesusInfo();
        kesus->Config = c.Tx.GetKesus().GetConfig();
        kesus->Version = 1;
        kesus->KesusShardIdx = c.Changes.CreateShard(*c.TxState,
            TShardInfo::KesusInfo(c.Id.GetTxId(), c.PathId()).WithBindedChannels(channels));
        c.Changes.Create(c.PathId(), kesus);
    }

    static void OnPlan(TStepContext& c) {
        ++c.Changes.Edit<TKesusInfo>(c.PathId()).Version; // KIKIMR-9036: version 1 was visible before the end
    }
};

struct TAlterKesus {
    static constexpr TPartDesc Desc{
        .Name = "TAlterKesus",
        .Type = TTxState::TxAlterKesus,
        .Kind = EKind::Alter,
        .Target = NKikimrSchemeOp::EPathTypeKesus,
    };
    using TObject = TKesusInfo;
    // The part ends at its plan step, Done is not stored.
    using TSteps = TChain<
        NStep::TAsk<TTxState::ConfigureParts, TSetConfig>,
        NStep::TPlan<>>;

    static void Resolve(TCheckContext& c) {
        const auto& alter = c.Tx.GetKesus();
        c.Target = alter.HasPathId()
            ? c.Resolve(c.SS.MakeLocalId(alter.GetPathId()))
            : c.Resolve(c.Tx.GetWorkingDir()).Dive(alter.GetName());
        if (c.Target.IsResolved() && !c.Target.Base()->IsRoot()) {
            c.Parent = c.Target.Parent();
        }
    }

    static std::optional<TRefusal> CheckRequest(const TCheckContext& c) {
        const auto& alter = c.Tx.GetKesus();
        if (!alter.HasName() && !alter.HasPathId()) {
            return TRefusal{NKikimrScheme::StatusInvalidParameter, "Neither kesus name nor pathId in Kesus"};
        }
        return std::nullopt;
    }

    static TChecked<> Check(const TCheckContext& c) {
        const auto& alter = c.Tx.GetKesus();
        if (alter.HasKesusTabletId() || alter.HasVersion()) {
            return TRefusal{NKikimrScheme::StatusInvalidParameter, "Setting schemeshard owned properties is not allowed"};
        }
        if (!alter.HasConfig()) {
            return TRefusal{NKikimrScheme::StatusInvalidParameter, "Missing changes to coordination node config"};
        }
        if (!alter.GetConfig().path().empty()) {
            return TRefusal{NKikimrScheme::StatusInvalidParameter, "Setting path is not allowed"};
        }
        if (c.SS.KesusInfos.at(c.Target->PathId)->AlterConfig) {
            return TRefusal{NKikimrScheme::StatusMultipleModifications, "There's another alter in flight"};
        }
        return TNothing{};
    }

    static void Apply(TApplyContext& c, TNothing&) {
        auto& kesus = c.Changes.Edit<TKesusInfo>(c.PathId());
        kesus.AlterConfig = MakeHolder<Ydb::Coordination::Config>(kesus.Config);
        kesus.AlterConfig->MergeFrom(c.Tx.GetKesus().GetConfig());
        kesus.AlterVersion = kesus.Version + 1;
        c.Changes.UseShard(*c.TxState, kesus.KesusShardIdx, TTxState::ConfigureParts);
    }

    static void OnPlan(TStepContext& c) {
        c.Changes.Edit<TKesusInfo>(c.PathId()).FinishAlter();
    }
};

struct TDropKesus {
    static constexpr TPartDesc Desc{
        .Name = "TDropKesus",
        .Type = TTxState::TxDropKesus,
        .Kind = EKind::Drop,
        .Target = NKikimrSchemeOp::EPathTypeKesus,
    };
    using TObject = TKesusInfo;
    // The part ends at its plan step, Done is not stored.
    using TSteps = TChain<NStep::TDeleteShards, NStep::TPlan<>>;

    static TChecked<> Check(const TCheckContext&) {
        return TNothing{};
    }

    static void Apply(TApplyContext& c, TNothing&) {
        c.Changes.UseShard(*c.TxState, c.SS.KesusInfos.at(c.PathId())->KesusShardIdx, TTxState::DeleteParts);
    }

    static void OnPlan(TStepContext& c) {
        for (const auto& shard : c.TxState.Shards) { // KIKIMR-13173
            c.Operation.OnComplete.DeleteShard(shard.Idx);
        }
    }
};

} // namespace

DECL_REQUEST_NAME(ESchemeOpCreateKesus, Kesus)
DECL_PART_FACTORY(CreateNewKesus, TCreateKesus)
DECL_PART_FACTORY(CreateAlterKesus, TAlterKesus)
DECL_PART_FACTORY(CreateDropKesus, TDropKesus)

} // namespace NKikimr::NSchemeShard
