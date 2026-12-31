#include <ydb/core/tx/schemeshard/declarative/declared.h>
#include <ydb/core/tx/schemeshard/declarative/ops/channel_profiles.h>

#include <ydb/core/filestore/core/filestore.h>

namespace NKikimr::NSchemeShard {

namespace {

using namespace NDecl;

struct TNextFileStore {
    TFileStoreInfo::TPtr FileStore;
    TChannelsBindings Channels;
};

std::optional<TRefusal> BindChannels(const TCheckContext& c, const NKikimrFileStore::TConfig& config, TChannelsBindings& channels) {
    if (!BindProfiles(c, config.GetExplicitChannelProfiles(), channels)) {
        return BadParameter("Unable to construct channel binding for filestore with the storage pool");
    }
    return std::nullopt;
}

std::optional<TRefusal> CheckSpace(const TCheckContext& c, const TFileStoreInfo& next, const TFileStoreSpace& old) {
    TString error;
    if (!c.SS.PathsById.at(c.Target.GetPathIdForDomain())->CheckFileStoreSpaceChange(next.GetFileStoreSpace(), old, error)) {
        return TRefusal{NKikimrScheme::StatusPreconditionFailed, error};
    }
    return std::nullopt;
}

struct TSetConfig {
    using TReply = TEvFileStore::TEvUpdateConfigResponse;

    static THolder<IEventBase> Request(TStepContext& c, const TShardIdx& shard) {
        auto& fs = *c.SS.FileStoreInfos.at(c.PathId());
        fs.IndexShardIdx = shard;
        fs.IndexTabletId = c.SS.ShardInfos.at(shard).TabletID;

        auto event = MakeHolder<TEvFileStore::TEvUpdateConfig>();
        event->Record.SetTxId(ui64(c.Id.GetTxId()));
        *event->Record.MutableConfig() = fs.AlterConfig ? *fs.AlterConfig : fs.Config;
        event->Record.MutableConfig()->SetVersion(fs.AlterConfig ? fs.AlterVersion : fs.Version);
        return event;
    }

    static TTabletId From(const TReply& reply) {
        return TTabletId(reply.Record.GetOrigin());
    }

    static EReply OnReply(TStepContext&, const TShardIdx&, const TReply& reply) {
        switch (reply.Record.GetStatus()) {
        case NKikimrFileStore::OK:
            return EReply::Done;
        case NKikimrFileStore::ERROR_UPDATE_IN_PROGRESS:
            return EReply::Wait;
        default:
            return EReply::Stop;
        }
    }
};

struct TCreateFileStore {
    static constexpr TPartDesc Desc{
        .Name = "TCreateFileStore",
        .Type = TTxState::TxCreateFileStore,
        .Kind = EKind::Create,
        .Target = NKikimrSchemeOp::EPathTypeFileStore,
    };
    using TObject = TFileStoreInfo;
    using TSteps = TChain<
        NStep::TCreateShards,
        NStep::TAsk<TTxState::ConfigureParts, TSetConfig>,
        NStep::TPlan<>,
        NStep::TDone>;

    static TString Name(const TTxTransaction& tx) {
        return tx.GetCreateFileStore().GetName();
    }

    static void CheckTarget(const TCheckContext&, const TPath::TChecker& checks) {
        checks
            .ShardsLimit()
            .PathShardsLimit();
    }

    static TChecked<TNextFileStore> Check(const TCheckContext& c) {
        const auto& config = c.Tx.GetCreateFileStore().GetConfig();
        TNextFileStore next{.FileStore = new TFileStoreInfo()};
        if (auto refusal = CheckProfileCount(config.GetExplicitChannelProfiles())) {
            return *refusal;
        }
        if (auto refusal = BindChannels(c, config, next.Channels)) {
            return *refusal;
        }
        if (!config.HasBlockSize()) {
            return TRefusal{NKikimrScheme::StatusSchemeError, "Block size is required"};
        }
        if (config.GetBlockSize() == 0) {
            return BadParameter("Non zero block size is required");
        }
        if (config.HasVersion()) {
            return TRefusal{NKikimrScheme::StatusSchemeError, "Setting version is not allowed"};
        }
        if (TString error; !TFileStoreInfo::ValidateFileStoreConfigSpaceOverflow(config.GetBlockSize(), config.GetBlocksCount(), error)) {
            return BadParameter(error);
        }
        next.FileStore->Version = 1;
        next.FileStore->Config = config;
        if (auto refusal = CheckSpace(c, *next.FileStore, {})) {
            return *refusal;
        }
        return next;
    }

    static void Apply(TApplyContext& c, TNextFileStore& next) {
        next.FileStore->IndexShardIdx = c.Changes.CreateShard(*c.TxState,
            TShardInfo::FileStoreInfo(c.Id.GetTxId(), c.PathId()).WithBindedChannels(next.Channels));
        c.Changes.Create(c.PathId(), next.FileStore);
        c.Changes.EditDomainPath(c.PathId()).ChangeFileStoreSpaceBegin(next.FileStore->GetFileStoreSpace(), {});
    }
};

struct TAlterFileStore {
    static constexpr TPartDesc Desc{
        .Name = "TAlterFileStore",
        .Type = TTxState::TxAlterFileStore,
        .Kind = EKind::Alter,
        .Target = NKikimrSchemeOp::EPathTypeFileStore,
    };
    using TObject = TFileStoreInfo;
    // The part ends at its plan step, Done is not stored.
    using TSteps = TChain<
        NStep::TCreateShards,
        NStep::TAsk<TTxState::ConfigureParts, TSetConfig>,
        NStep::TPlan<>>;

    static void Resolve(TCheckContext& c) {
        const auto& alter = c.Tx.GetAlterFileStore();
        c.ResolveTarget(alter.HasPathId(), alter.GetPathId(), alter.GetName());
    }

    static std::optional<TRefusal> CheckRequest(const TCheckContext& c) {
        const auto& alter = c.Tx.GetAlterFileStore();
        if (!alter.HasName() && !alter.HasPathId()) {
            return BadParameter("Neither name nor pathId are present in FileStore");
        }
        return std::nullopt;
    }

    static TChecked<TNextFileStore> Check(const TCheckContext& c) {
        const auto& fs = *c.SS.FileStoreInfos.at(c.Target->PathId);
        const auto& request = c.Tx.GetAlterFileStore();
        const auto& alter = request.GetConfig();
        if (fs.AlterConfig) {
            return TRefusal{NKikimrScheme::StatusMultipleModifications, "There is another operation in flight"};
        }
        if (request.HasIndexTabletId() || request.HasVersion()) {
            return BadParameter("Setting schemeshard owned properties is not allowed");
        }
        if (!request.HasConfig()) {
            return BadParameter("Missing changes to FileStore config");
        }
        if (alter.HasBlockSize()) {
            return BadParameter("Cannot change block size after creation");
        }
        if (alter.HasVersion() && alter.GetVersion() != fs.Version) {
            return TRefusal{NKikimrScheme::StatusPreconditionFailed, "Wrong version in config"};
        }
        if (TString error; !TFileStoreInfo::ValidateFileStoreConfigSpaceOverflow(fs.Config.GetBlockSize(), alter.GetBlocksCount(), error)) {
            return BadParameter(error);
        }
        if (auto refusal = CheckProfileChange(fs.Config, alter)) {
            return *refusal;
        }

        TNextFileStore next{.FileStore = new TFileStoreInfo()};
        if (auto refusal = BindChannels(c, alter.ExplicitChannelProfilesSize() ? alter : fs.Config, next.Channels)) {
            return *refusal;
        }
        // The config loses its profiles in an alter without them, the tablet keeps its channels.
        if (next.Channels.size() < c.SS.ShardInfos.at(fs.IndexShardIdx).BindedChannels.size()) {
            return BadParameter("Cannot reduce the number of channel profiles");
        }
        next.FileStore->Config = alter;
        next.FileStore->Config.SetBlockSize(fs.Config.GetBlockSize());
        if (auto refusal = CheckSpace(c, *next.FileStore, fs.GetFileStoreSpace())) {
            return *refusal;
        }
        return next;
    }

    static void Apply(TApplyContext& c, TNextFileStore& next) {
        auto& fs = c.Changes.Edit<TFileStoreInfo>(c.PathId());
        const auto oldSpace = fs.GetFileStoreSpace();
        fs.PrepareAlter(c.Tx.GetAlterFileStore().GetConfig());
        c.Changes.EditDomainPath(c.PathId()).ChangeFileStoreSpaceBegin(fs.GetFileStoreSpace(), oldSpace);

        if (auto& bound = c.Changes.EditShard(fs.IndexShardIdx).BindedChannels; !bound.empty()) {
            bound = next.Channels;
        }
        c.Changes.UseShard(*c.TxState, fs.IndexShardIdx, TTxState::CreateParts);
    }

    // More space is taken in Propose, less space is given back here.
    static void OnPlan(TStepContext& c) {
        auto& fs = c.Changes.Edit<TFileStoreInfo>(c.PathId());
        const auto oldSpace = fs.GetFileStoreSpace();
        fs.FinishAlter();
        c.Changes.EditDomainPath(c.PathId()).ChangeFileStoreSpaceCommit(fs.GetFileStoreSpace(), oldSpace);
    }
};

struct TDropFileStore {
    static constexpr TPartDesc Desc{
        .Name = "TDropFileStore",
        .Type = TTxState::TxDropFileStore,
        .Kind = EKind::Drop,
        .Target = NKikimrSchemeOp::EPathTypeFileStore,
    };
    using TObject = TFileStoreInfo;
    // The part ends at its plan step, Done is not stored.
    using TSteps = TChain<NStep::TDeleteShards, NStep::TPlan<>>;

    static TChecked<> Check(const TCheckContext&) {
        return TNothing{};
    }

    static void Apply(TApplyContext& c, TNothing&) {
        c.Changes.UseShard(*c.TxState, c.SS.FileStoreInfos.at(c.PathId())->IndexShardIdx, TTxState::DeleteParts);
    }

    static void OnPlan(TStepContext& c) {
        for (const auto& shard : c.TxState.Shards) { // KIKIMR-13173
            c.Operation.OnComplete.DeleteShard(shard.Idx);
        }
        c.Changes.EditDomainPath(c.PathId()).ChangeFileStoreSpaceCommit({}, c.SS.FileStoreInfos.at(c.PathId())->GetFileStoreSpace());
    }
};

} // namespace

DECL_REQUEST_NAME(ESchemeOpCreateFileStore, CreateFileStore)
DECL_PART_FACTORY(CreateNewFileStore, TCreateFileStore)
DECL_PART_FACTORY(CreateAlterFileStore, TAlterFileStore)
DECL_PART_FACTORY(CreateDropFileStore, TDropFileStore)

} // namespace NKikimr::NSchemeShard
