#include <ydb/core/tx/schemeshard/declarative/declared.h>

#include <ydb/core/base/auth.h>
#include <ydb/core/tx/replication/controller/public_events.h>
#include <ydb/core/util/proto_duration.h>

#include <yql/essentials/public/udf/udf_data_type.h>

#include <google/protobuf/util/time_util.h>

namespace NKikimr::NSchemeShard {

namespace {

using namespace NDecl;
namespace TEvController = NReplication::TEvController;
using TDescription = NKikimrSchemeOp::TReplicationDescription;
using TConfig = NKikimrReplication::TReplicationConfig;
using TState = NKikimrReplication::TReplicationState;

// Messages of the controller.

template <class TEvent>
THolder<TEvent> NewRequest(const TStepContext& c) {
    auto event = MakeHolder<TEvent>();
    c.PathId().ToProto(event->Record.MutablePathId());
    event->Record.MutableOperationId()->SetTxId(ui64(c.Id.GetTxId()));
    event->Record.MutableOperationId()->SetPartId(c.Id.GetSubTxId());
    return event;
}

template <class TEvent, auto... GOOD>
struct TControllerReply {
    using TReply = TEvent;

    static TTabletId From(const TReply& reply) {
        return TTabletId(reply.Record.GetOrigin());
    }

    static EReply OnReply(TStepContext&, const TShardIdx&, const TReply& reply) {
        return ((reply.Record.GetStatus() == GOOD) || ...) ? EReply::Done : EReply::Stop;
    }
};

void FillLocation(const TStepContext& c, NKikimrReplication::TReplicationLocationConfig& location) {
    location.SetPath(c.Target.PathString());

    const auto& attrs = c.SS.PathsById.at(c.SS.RootPathId())->UserAttrs->Attrs;
    if (const auto* id = attrs.FindPtr("cloud_id")) {
        location.SetYcCloudId(*id);
    }
    if (const auto* id = attrs.FindPtr("folder_id")) {
        location.SetYcFolderId(*id);
    }
    if (const auto* id = attrs.FindPtr("database_id")) {
        location.SetYcResourceId(*id);
    }
    if (const auto* id = attrs.FindPtr(ATTR_MONITORING_PROJECT_ID)) {
        location.SetMonitoringProjectId(*id);
    }
}

struct TCreateAtController : TControllerReply<TEvController::TEvCreateReplicationResult,
    NKikimrReplication::TEvCreateReplicationResult::SUCCESS, NKikimrReplication::TEvCreateReplicationResult::ALREADY_EXISTS>
{
    static THolder<IEventBase> Request(TStepContext& c, const TShardIdx&) {
        auto event = NewRequest<TEvController::TEvCreateReplication>(c);
        *event->Record.MutableConfig() = c.SS.Replications.at(c.PathId())->AlterData->Description.GetConfig();
        event->Record.SetDatabase(TPath::Init(c.SS.RootPathId(), &c.SS).PathString());
        FillLocation(c, *event->Record.MutableLocation());
        return event;
    }
};

struct TAlterAtController : TControllerReply<TEvController::TEvAlterReplicationResult,
    NKikimrReplication::TEvAlterReplicationResult::SUCCESS>
{
    static THolder<IEventBase> Request(TStepContext& c, const TShardIdx&) {
        const auto& current = *c.SS.Replications.at(c.PathId());
        const auto& next = current.AlterData->Description;

        auto event = NewRequest<TEvController::TEvAlterReplication>(c);
        *event->Record.MutableConfig() = next.GetConfig();
        if (next.GetState().GetStateCase() != current.Description.GetState().GetStateCase()) {
            *event->Record.MutableSwitchState() = next.GetState();
        }
        FillLocation(c, *event->Record.MutableLocation());
        return event;
    }

    static EReply OnReply(TStepContext& c, const TShardIdx& shard, const TReply& reply) {
        const auto result = TControllerReply::OnReply(c, shard, reply);
        if (result == EReply::Done && reply.Record.HasSchemaSyncEnabled() && !reply.Record.GetSchemaSyncEnabled()
            && c.SS.Replications.at(c.PathId())->AlterData->Description.GetConfig().GetSchemaSync().GetEnabled())
        {
            // The controller fell back to the fixed set of targets.
            StopSchemaSync(c.Changes.Edit<TReplicationInfo>(c.PathId()).AlterData->Description);
        }
        return result;
    }

    static void StopSchemaSync(TDescription& description) {
        auto& schemaSync = *description.MutableConfig()->MutableSchemaSync();
        schemaSync.SetEnabled(false);
        schemaSync.ClearFollowTopics();
    }
};

struct TDropAtController : TControllerReply<TEvController::TEvDropReplicationResult,
    NKikimrReplication::TEvDropReplicationResult::SUCCESS, NKikimrReplication::TEvDropReplicationResult::NOT_FOUND>
{
    static THolder<IEventBase> Request(TStepContext& c, const TShardIdx&) {
        auto event = NewRequest<TEvController::TEvDropReplication>(c);
        event->Record.SetCascade(c.TxState.TxType == TTxState::TxDropReplicationCascade);
        if (c.TxState.ReplicationSourceCleanup != NKikimrReplication::SOURCE_CLEANUP_POLICY_DROP) {
            event->Record.SetSourceCleanup(c.TxState.ReplicationSourceCleanup);
        }
        return event;
    }
};

// Checks.

using TRefused = std::optional<TRefusal>;

TRefusal Invalid(const TString& reason) {
    return {NKikimrScheme::StatusInvalidParameter, reason};
}

TRefusal Disabled(const TString& reason) {
    return {NKikimrScheme::StatusPreconditionFailed, reason};
}

TRefusal NotAvailable(const TString& reason) {
    return {NKikimrScheme::StatusNotAvailable, reason};
}

bool IsAlive(const TPath& path) {
    return path.IsResolved() && !path.IsDeleted() && !path.IsUnderDeleting() && !path.IsUnderMoving();
}

TRefused CheckDirectory(const TCheckContext& c, const TString& path) {
    if (!IsAlive(c.Resolve(path))) {
        return NotAvailable(TStringBuilder() << "The transfer destination directory path '" << path << "' not found");
    }
    return std::nullopt;
}

// For the settings of a new transfer and of an alter.
TRefused CheckBatching(const auto& batching) {
    if (batching.HasBatchSizeBytes() && batching.GetBatchSizeBytes() > 1_GB) {
        return Invalid("Batch size must be less than or equal to 1Gb");
    }
    if (batching.HasFlushIntervalMilliSeconds()) {
        const auto interval = TDuration::MilliSeconds(batching.GetFlushIntervalMilliSeconds());
        if (interval < TDuration::Seconds(1)) {
            return Invalid("Flush interval must be greater than or equal to 1 second");
        }
        if (interval > TDuration::Hours(24)) {
            return Invalid("Flush interval must be less than or equal to 24 hours");
        }
    }
    return std::nullopt;
}

TRefused CheckAvailabilityPeriod(const NKikimrReplication::TAvailabilityPeriod& period) {
    if (!period.HasDuration()) {
        return period.HasUnlimited() ? std::nullopt : TRefused(Invalid("Availability period is not set"));
    }
    const auto& duration = period.GetDuration();
    if (!google::protobuf::util::TimeUtil::IsDurationValid(duration)
        || duration.seconds() < 0 || duration.nanos() < 0
        || (duration.seconds() == 0 && duration.nanos() == 0))
    {
        return Invalid("Availability period must be a positive, representable duration");
    }
    if (GetDuration(duration).MicroSeconds() >= NYql::NUdf::MAX_TIMESTAMP) {
        return Invalid("Availability period cannot be represented as SQL Interval after rounding to milliseconds");
    }
    return std::nullopt;
}

// What differs between the two kinds of objects.

struct TReplicationKind {
    static constexpr auto Type = NKikimrSchemeOp::EPathTypeReplication;

    static TRefused CheckNew(const TCheckContext&, const TDescription& description) {
        const auto& config = description.GetConfig();
        if (!AppData()->FeatureFlags.GetEnableReplication()) {
            return Disabled("Asynchronous replication is disabled");
        }
        if (config.HasTransferSpecific()) {
            return Invalid("Wrong replication configuration");
        }
        if (description.HasState()) {
            return Invalid("Cannot create replication with explicit state");
        }
        return config.HasAvailabilityPeriod() ? CheckAvailabilityPeriod(config.GetAvailabilityPeriod()) : std::nullopt;
    }

    static void SetDefaults(const TCheckContext&, TConfig& config) {
        auto& period = *config.MutableAvailabilityPeriod();
        if (period.HasDuration()) {
            SetDuration(GetDuration(period.GetDuration()), *period.MutableDuration());
        } else {
            period.MutableUnlimited();
        }
        if (!config.HasInitialScan()) {
            config.SetInitialScan(AppData()->ReplicationConfig.GetInitialScan());
        }
    }

    static TRefused CheckAlter(const TCheckContext&, const TDescription&) {
        return std::nullopt;
    }
};

struct TTransferKind {
    static constexpr auto Type = NKikimrSchemeOp::EPathTypeTransfer;

    static TRefused CheckNew(const TCheckContext& c, const TDescription& description) {
        const auto& config = description.GetConfig();
        if (!config.HasTransferSpecific()) {
            return Invalid("Wrong transfer configuration");
        }
        if (config.HasAvailabilityPeriod()) {
            return Invalid("Availability period is only supported for replication");
        }
        if (description.HasState()) {
            return Invalid("Cannot create transfer with explicit state");
        }
        if (auto refusal = CheckBatching(config.GetTransferSpecific().GetBatching())) {
            return refusal;
        }

        const auto& target = config.GetTransferSpecific().GetTarget();
        const auto table = c.Resolve(target.GetDstPath());
        if (!IsAlive(table)) {
            return NotAvailable(TStringBuilder() << "The transfer destination path '" << target.GetDstPath() << "' not found");
        }
        if (!table->IsColumnTable() && !table->IsTable()) {
            return NotAvailable(TStringBuilder() << "The transfer destination path '" << target.GetDstPath() << "' isn`t a table");
        }
        if (target.HasDirectoryPath()) {
            if (auto refusal = CheckDirectory(c, target.GetDirectoryPath())) {
                return refusal;
            }
        }
        if (!AppData()->TransferWriterFactory) {
            return NotAvailable("The transfer is only available in the Enterprise version");
        }
        return std::nullopt;
    }

    static void SetDefaults(const TCheckContext& c, TConfig& config) {
        config.MutableTransferSpecific()->SetRunAsUser(c.Owner);
        config.ClearInitialScan();
    }

    static TRefused CheckAlter(const TCheckContext& c, const TDescription& alter) {
        if (auto refusal = CheckBatching(alter.GetAlterTransfer())) {
            return refusal;
        }
        if (auto refusal = CheckBatching(alter.GetConfig().GetTransferSpecific().GetBatching())) {
            return refusal;
        }
        return alter.GetAlterTransfer().HasDirectoryPath()
            ? CheckDirectory(c, alter.GetAlterTransfer().GetDirectoryPath())
            : std::nullopt;
    }
};

TRefused CheckOptions(const TCheckContext& c, const TConfig& config) {
    const bool transfer = config.HasTransferSpecific();
    if (config.GetConsistencySettings().HasGlobal() && !transfer && !AppData()->FeatureFlags.GetEnableCdcKeyRangePartitioning()) {
        return Disabled("Asynchronous replication with GLOBAL consistency level is disabled (EnableCdcKeyRangePartitioning)");
    }
    if (config.HasConsumerName()) {
        if (config.GetConsumerName().empty()) {
            return Invalid("CONSUMER must not be empty");
        }
        if (transfer) {
            return Invalid("CONSUMER is not supported for transfers; use the transfer's CONSUMER option");
        }
    }
    if (config.GetSrcConnectionParams().HasCaCert() && !config.GetSrcConnectionParams().GetEnableSsl()) {
        return Invalid("CA_CERT has no effect in non-secure mode");
    }
    if (!config.HasBootstrap()) {
        return std::nullopt;
    }

    if (transfer) {
        return Invalid("BOOTSTRAP is not supported for a transfer");
    }
    if (config.HasInitialScan() && config.GetInitialScan() != (config.GetBootstrap() == TConfig::BOOTSTRAP_MODE_SCAN)) {
        return Invalid("BOOTSTRAP and INITIAL_SCAN contradict each other");
    }
    // It demotes tables of others, so "all users are admins by default" is not enough.
    const bool clusterAdmin = IsAdministrator(AppData(), c.UserToken) && !AppData()->AdministrationAllowedSIDs.empty();
    if (config.GetBootstrap() == TConfig::BOOTSTRAP_MODE_SWITCHOVER && !clusterAdmin) {
        return TRefusal{NKikimrScheme::StatusAccessDenied, "BOOTSTRAP = 'SWITCHOVER' requires a cluster administrator"};
    }
    return std::nullopt;
}

// Root kinds are not checked here: the source is another cluster, the controller checks them.
bool QualifiesForSchemaSync(const TConfig& config) {
    const auto& flags = AppData()->FeatureFlags;
    const auto bootstrap = config.GetBootstrap();
    return flags.GetEnableAsyncReplicationSchemaSync()
        && flags.GetEnableAsyncReplicationSchemaChanges()
        && config.GetConsistencySettings().HasRow()
        && config.GetInitialScan()
        && (bootstrap == TConfig::BOOTSTRAP_MODE_UNSPECIFIED || bootstrap == TConfig::BOOTSTRAP_MODE_SCAN)
        && !config.GetSrcConnectionParams().GetEndpoint().empty()
        && config.HasSpecific()
        && config.GetSpecific().TargetsSize() > 0;
}

template <class TKind>
TDescription WithDefaults(const TCheckContext& c, TDescription result) {
    auto& config = *result.MutableConfig();
    if (config.GetSrcConnectionParams().GetCredentialsCase() == NKikimrReplication::TConnectionParams::CREDENTIALS_NOT_SET) {
        config.MutableSrcConnectionParams()->MutableOAuthToken()->SetToken(BUILTIN_ACL_ROOT);
    }
    if (config.GetConsistencySettings().GetLevelCase() == NKikimrReplication::TConsistencySettings::LEVEL_NOT_SET) {
        config.MutableConsistencySettings()->MutableRow();
    }
    if (config.HasBootstrap()) {
        config.SetInitialScan(config.GetBootstrap() == TConfig::BOOTSTRAP_MODE_SCAN);
    }
    TKind::SetDefaults(c, config);

    config.ClearSchemaSync();
    if (QualifiesForSchemaSync(config)) {
        config.MutableSchemaSync()->SetEnabled(true);
        if (AppData()->FeatureFlags.GetEnableTopicReplication()) {
            config.MutableSchemaSync()->SetFollowTopics(true);
        }
    }

    // A switchover has nothing to wait for: its destination tables already hold the data.
    if (config.GetInitialScan() || config.GetBootstrap() == TConfig::BOOTSTRAP_MODE_SWITCHOVER) {
        result.MutableState()->MutableStandBy();
    } else {
        result.MutableState()->MutablePaused();
    }
    return result;
}

// Changes of an alter. Each returns the reason of a refusal.

TRefused ChangeState(TDescription& description, const TState& state) {
    const auto to = state.GetStateCase();
    switch (description.GetState().GetStateCase()) {
    case TState::kStandBy:
        if (to != TState::kPaused && to != TState::kDone) {
            return Invalid("Cannot switch state");
        }
        break;
    case TState::kPaused:
        if (to != TState::kStandBy && to != TState::kDone) {
            return Invalid("Cannot switch state");
        }
        break;
    case TState::kDone:
        return Invalid("Cannot switch state");
    default:
        return Invalid("State not set");
    }
    *description.MutableState() = state;
    return std::nullopt;
}

TRefused ChangeIamCredentials(NKikimrReplication::TIamCredentials& iam, const NKikimrReplication::TIamCredentials& patch) {
    if (patch.HasResourceId()) {
        return Invalid("RESOURCE_ID cannot be set by ALTER");
    }
    if (patch.HasServiceAccountId() && patch.GetServiceAccountId() != iam.GetServiceAccountId()) {
        iam.SetServiceAccountId(patch.GetServiceAccountId());
        iam.ClearResourceId();
    }
    if (iam.GetServiceAccountId().empty()) {
        return Invalid("SERVICE_ACCOUNT_ID is required for IAM authentication");
    }

    // The gateway emits an empty InitialToken for an account-only ALTER.
    const auto& token = patch.GetInitialToken();
    if (token.HasToken() || token.HasTokenSecretName()) {
        *iam.MutableInitialToken() = token;
        iam.ClearResourceId();
    } else if (!iam.GetResourceId().empty()) {
        return std::nullopt; // the same source and account: no new discovery
    }
    const auto& initial = iam.GetInitialToken();
    if (initial.HasToken() == initial.HasTokenSecretName()
        || (initial.GetToken().empty() && initial.GetTokenSecretName().empty()))
    {
        return Invalid("IAM authentication requires exactly one non-empty INITIAL_TOKEN or INITIAL_TOKEN_SECRET_PATH");
    }
    return std::nullopt;
}

TRefused ChangeConnection(NKikimrReplication::TConnectionParams& params, const NKikimrReplication::TConnectionParams& patch) {
    const auto old = params;
    if (patch.HasEndpoint()) {
        params.SetEndpoint(patch.GetEndpoint());
    }
    if (patch.HasDatabase()) {
        params.SetDatabase(patch.GetDatabase());
    }
    if (patch.HasEnableSsl()) {
        params.SetEnableSsl(patch.GetEnableSsl());
        if (!params.GetEnableSsl()) {
            params.ClearCaCert();
        }
    }
    if (patch.HasCaCert()) {
        if (!params.GetEnableSsl()) {
            return Invalid("CA_CERT has no effect in non-secure mode");
        }
        params.SetCaCert(patch.GetCaCert());
    }
    if (patch.HasStaticCredentials()) {
        const auto& from = patch.GetStaticCredentials();
        auto& to = *params.MutableStaticCredentials();
        if (from.HasUser()) {
            to.SetUser(from.GetUser());
        }
        if (from.HasPassword()) {
            to.SetPassword(from.GetPassword());
            to.ClearPasswordSecretName();
        }
        if (from.HasPasswordSecretName()) {
            to.SetPasswordSecretName(from.GetPasswordSecretName());
            to.ClearPassword();
        }
    }
    if (patch.HasOAuthToken()) {
        const auto& from = patch.GetOAuthToken();
        if (from.HasToken()) {
            params.MutableOAuthToken()->SetToken(from.GetToken());
            params.MutableOAuthToken()->ClearTokenSecretName();
        }
        if (from.HasTokenSecretName()) {
            params.MutableOAuthToken()->SetTokenSecretName(from.GetTokenSecretName());
            params.MutableOAuthToken()->ClearToken();
        }
    }

    // A new source needs discovery even if ALTER did not specify credentials.
    const bool sourceChanged = params.GetEndpoint() != old.GetEndpoint()
        || params.GetDatabase() != old.GetDatabase()
        || params.GetEnableSsl() != old.GetEnableSsl()
        || params.GetCaCert() != old.GetCaCert();
    if (patch.HasIamCredentials() || (params.HasIamCredentials() && sourceChanged)) {
        auto& iam = *params.MutableIamCredentials();
        if (sourceChanged) {
            iam.ClearResourceId();
        }
        return ChangeIamCredentials(iam, patch.GetIamCredentials());
    }
    return std::nullopt;
}

TRefused ChangeConfig(TDescription& description, const TConfig& patch) {
    if (patch.HasConsumerName()) {
        return Invalid("CONSUMER can only be set when creating replication");
    }
    if (patch.HasAvailabilityPeriod()) {
        return Invalid("Availability period can only be set when creating replication");
    }
    switch (description.GetState().GetStateCase()) {
    case TState::kStandBy:
        return Invalid("Please ensure the replication is not in StandBy state before attempting to modify its settings."
            " Modifications are not allowed in StandBy state");
    case TState::kPaused:
    case TState::kDone:
        break;
    default:
        return Invalid("State not set");
    }
    if (!patch.HasSrcConnectionParams()) {
        return std::nullopt;
    }

    const auto& now = description.GetConfig().GetSrcConnectionParams();
    const auto& params = patch.GetSrcConnectionParams();
    if (description.GetConfig().GetSchemaSync().GetEnabled()
        && ((params.HasEndpoint() && params.GetEndpoint() != now.GetEndpoint())
            || (params.HasDatabase() && params.GetDatabase() != now.GetDatabase())))
    {
        return Invalid("Cannot change the source endpoint or database of a replication with schema sync");
    }
    if (params.HasStaticCredentials() && !params.GetStaticCredentials().HasUser() && !now.GetStaticCredentials().HasUser()) {
        return Invalid("User is not set");
    }
    return ChangeConnection(*description.MutableConfig()->MutableSrcConnectionParams(), params);
}

TRefused ChangeTransfer(TDescription& description, const TDescription::TAlterTransfer& patch) {
    if (!description.GetConfig().HasTransferSpecific()) {
        const char* name = patch.HasTransformLambda() ? "TransformLambda"
            : patch.HasFlushIntervalMilliSeconds() ? "FlushInterval"
            : patch.HasBatchSizeBytes() ? "BatchSize"
            : patch.HasDirectoryPath() ? "DirectoryPath"
            : nullptr;
        return name ? TRefused(Invalid(TStringBuilder() << "Change " << name << " allowed only for transfer")) : std::nullopt;
    }
    auto& transfer = *description.MutableConfig()->MutableTransferSpecific();
    if (patch.HasTransformLambda()) {
        transfer.MutableTarget()->SetTransformLambda(patch.GetTransformLambda());
    }
    if (patch.HasFlushIntervalMilliSeconds()) {
        transfer.MutableBatching()->SetFlushIntervalMilliSeconds(patch.GetFlushIntervalMilliSeconds());
    }
    if (patch.HasBatchSizeBytes()) {
        transfer.MutableBatching()->SetBatchSizeBytes(patch.GetBatchSizeBytes());
    }
    if (patch.HasDirectoryPath()) {
        transfer.MutableTarget()->SetDirectoryPath(patch.GetDirectoryPath());
    }
    return std::nullopt;
}

// Only the controller reports its fallback to the fixed set of targets, in any state.
bool IsSchemaSyncFallback(const TCheckContext& c, const TDescription& alter) {
    auto rest = alter.GetConfig();
    rest.ClearSchemaSync();
    return c.Tx.GetInternal() && !alter.GetConfig().GetSchemaSync().GetEnabled()
        && !rest.ByteSizeLong() && !alter.HasAlterTransfer();
}

void ApplyAlter(TStepContext& c) {
    c.Changes.Replace(c.PathId(), c.SS.Replications.at(c.PathId())->AlterData);
}

// Operations. The stored types are common for both kinds.

struct TNewReplication {
    TDescription Description;
    TChannelsBindings Channels;
};

template <class TKind>
struct TCreateReplication {
    static constexpr TPartDesc Desc{
        .Name = "TCreateReplication",
        .Type = TTxState::TxCreateReplication,
        .Kind = EKind::Create,
        .Target = TKind::Type,
    };
    using TObject = TReplicationInfo;
    using TSteps = TChain<
        NStep::TCreateShards,
        NStep::TAsk<TTxState::ConfigureParts, TCreateAtController>,
        NStep::TPlan<>,
        NStep::TDone>;

    static TString Name(const TTxTransaction& tx) {
        return tx.GetReplication().GetName();
    }

    static TRefused CheckRequest(const TCheckContext& c) {
        return TKind::CheckNew(c, c.Tx.GetReplication());
    }

    static void CheckTarget(const TCheckContext&, const TPath::TChecker& checks) {
        checks.ShardsLimit(1);
    }

    static TChecked<TNewReplication> Check(const TCheckContext& c) {
        if (auto refusal = CheckOptions(c, c.Tx.GetReplication().GetConfig())) {
            return *refusal;
        }
        TNewReplication result{.Description = WithDefaults<TKind>(c, c.Tx.GetReplication())};
        if (!c.SS.ResolveTabletChannels(0, c.Parent.GetPathIdForDomain(), result.Channels)) {
            return Invalid("Unable to construct channel binding for replication controller with the storage pool");
        }
        return result;
    }

    static void Apply(TApplyContext& c, TNewReplication& data) {
        auto replication = TReplicationInfo::Create(std::move(data.Description));
        replication->AlterData->ControllerShardIdx = c.Changes.CreateShard(*c.TxState,
            TShardInfo::ReplicationControllerInfo(c.Id.GetTxId(), c.PathId()).WithBindedChannels(data.Channels));
        c.Changes.Create(c.PathId(), replication);
    }

    static constexpr auto OnPlan = ApplyAlter;
};

template <class TKind>
struct TAlterReplication {
    static constexpr TPartDesc Desc{
        .Name = "TAlterReplication",
        .Type = TTxState::TxAlterReplication,
        .Kind = EKind::Alter,
        .Target = TKind::Type,
    };
    using TObject = TReplicationInfo;
    using TSteps = TChain<
        NStep::TCreateShards, // nothing to create, but this state is stored
        NStep::TAsk<TTxState::ConfigureParts, TAlterAtController>,
        NStep::TPlan<>,
        NStep::TDone>;

    static void Resolve(TCheckContext& c) {
        const auto& alter = c.Tx.GetAlterReplication();
        c.Target = alter.HasPathId()
            ? c.Resolve(TPathId::FromProto(alter.GetPathId()))
            : c.Resolve(c.Tx.GetWorkingDir()).Dive(alter.GetName());
        if (c.Target.IsResolved()) {
            c.Parent = c.Target.Parent();
        }
    }

    static TRefused CheckRequest(const TCheckContext& c) {
        const auto& alter = c.Tx.GetAlterReplication();
        return alter.HasName() || alter.HasPathId() ? std::nullopt : TRefused(Invalid("Neither name nor pathId in Alter"));
    }

    static TChecked<TDescription> Check(const TCheckContext& c) {
        const auto& alter = c.Tx.GetAlterReplication();
        if (!alter.HasConfig() && !alter.HasState() && !alter.HasAlterTransfer()) {
            return Invalid("Empty alter");
        }
        if (alter.HasConfig() && alter.HasState()) {
            return Invalid("It is not allowed to change both settings and the state of the replication in the same query."
                " Please submit separate queries for each action");
        }
        if (auto refusal = TKind::CheckAlter(c, alter)) {
            return *refusal;
        }

        auto result = c.SS.Replications.at(c.Target->PathId)->Description;
        TRefused refusal;
        if (alter.HasState()) {
            refusal = ChangeState(result, alter.GetState());
        } else if (alter.GetConfig().HasSchemaSync()) {
            if (!IsSchemaSyncFallback(c, alter)) {
                refusal = Invalid("Schema sync can only be set when creating replication");
            } else if (result.GetConfig().HasSchemaSync()) {
                TAlterAtController::StopSchemaSync(result);
            }
        } else if (alter.HasConfig()) {
            refusal = ChangeConfig(result, alter.GetConfig());
        }
        if (!refusal && alter.HasAlterTransfer()) {
            refusal = ChangeTransfer(result, alter.GetAlterTransfer());
        }
        if (refusal) {
            return *refusal;
        }
        return result;
    }

    static void Apply(TApplyContext& c, TDescription& description) {
        auto& replication = c.Changes.Edit<TReplicationInfo>(c.PathId());
        replication.CreateNextVersion()->Description = std::move(description);
        c.Changes.UseShard(*c.TxState, replication.ControllerShardIdx, TTxState::ConfigureParts);
    }

    static constexpr auto OnPlan = ApplyAlter;
};

template <class TKind, bool CASCADE>
struct TDropReplication {
    static constexpr TPartDesc Desc{
        .Name = "TDropReplication",
        .Type = CASCADE ? TTxState::TxDropReplicationCascade : TTxState::TxDropReplication,
        .Kind = EKind::Drop,
        .Target = TKind::Type,
    };
    using TObject = TReplicationInfo;
    using TSteps = TChain<
        NStep::TAsk<TTxState::DropParts, TDropAtController>,
        NStep::TDeleteShards,
        NStep::TPlan<>,
        NStep::TDone>;
    using TPending = std::optional<TOperationId>;

    static bool IsAbandon(const TTxTransaction& tx) {
        return tx.GetDrop().GetReplicationSourceCleanup() == NKikimrReplication::SOURCE_CLEANUP_POLICY_ABANDON;
    }

    // A drop that waits for a lost source can be told to abandon it.
    static TPending FindPending(const TCheckContext& c) {
        if (TKind::Type != NKikimrSchemeOp::EPathTypeReplication || !IsAbandon(c.Tx) || !c.Target->PlannedToDrop()) {
            return std::nullopt;
        }
        if (const auto* operation = c.SS.Operations.FindPtr(c.Target->DropTxId)) {
            for (const auto& part : (*operation)->Parts) {
                const auto* tx = c.SS.TxInFlight.FindPtr(part->GetId());
                if (tx && tx->TargetPathId == c.Target->PathId
                    && (tx->TxType == TTxState::TxDropReplication || tx->TxType == TTxState::TxDropReplicationCascade))
                {
                    return part->GetId();
                }
            }
        }
        return std::nullopt;
    }

    static void TargetRule(const TCheckContext& c, const TPath::TChecker& checks) {
        checks
            .NotEmpty()
            .NotUnderDomainUpgrade()
            .IsAtLocalSchemeShard()
            .IsResolved()
            .NotDeleted()
            .FailOnWrongType(TKind::Type);
        if (checks && !FindPending(c)) {
            checks
                .NotUnderDeleting()
                .NotUnderOperation();
        }
    }

    static void ParentRule(const TCheckContext&, const TPath::TChecker& checks) {
        checks
            .NotUnderDomainUpgrade()
            .IsAtLocalSchemeShard()
            .IsResolved()
            .NotDeleted()
            .NotUnderDeleting()
            .IsCommonSensePath()
            .IsLikeDirectory();
    }

    static TChecked<TPending> Check(const TCheckContext& c) {
        if (TKind::Type != NKikimrSchemeOp::EPathTypeReplication
            && c.Tx.GetDrop().GetReplicationSourceCleanup() != NKikimrReplication::SOURCE_CLEANUP_POLICY_DROP)
        {
            return Invalid("Source cleanup can only be skipped for an async replication");
        }
        const auto pending = FindPending(c);
        if (pending && c.SS.TxInFlight.at(*pending).TxType != Desc.Type) {
            return Disabled("Cannot change CASCADE for a pending replication drop");
        }
        return pending;
    }

    static std::optional<TJoined> Join(TApplyContext& c, const TPending& pending) {
        if (!pending) {
            return std::nullopt;
        }
        auto& tx = c.SS.TxInFlight.at(*pending);
        if (tx.ReplicationSourceCleanup != NKikimrReplication::SOURCE_CLEANUP_POLICY_ABANDON) {
            c.Propose.MemChanges.GrabReplicationSourceCleanup(&c.SS, *pending);
            tx.ReplicationSourceCleanup = NKikimrReplication::SOURCE_CLEANUP_POLICY_ABANDON;
            c.Changes.Rows([id = *pending](TSchemeShard& ss, NIceDb::TNiceDb& db) { ss.PersistTxState(db, id); });
        }
        if (tx.State == TTxState::DropParts) {
            c.OnComplete.ActivateTx(*pending); // sends the request again
        }
        return TJoined{*pending, "Escalated the pending replication drop"};
    }

    static void Apply(TApplyContext& c, TPending&) {
        c.TxState->ReplicationSourceCleanup = c.Tx.GetDrop().GetReplicationSourceCleanup();
        c.Changes.UseShard(*c.TxState, c.SS.Replications.at(c.PathId())->ControllerShardIdx, TTxState::DropParts);
    }
};

template <class TKind>
ISubOperation::TPtr CreateDrop(TOperationId id, const auto& from, bool cascade) {
    if (cascade) {
        return MakeSubOperation<TDeclared<TDropReplication<TKind, true>>>(id, from);
    }
    return MakeSubOperation<TDeclared<TDropReplication<TKind, false>>>(id, from);
}

} // namespace

DECL_REQUEST_NAME(ESchemeOpCreateReplication, Replication)
DECL_REQUEST_NAME(ESchemeOpCreateTransfer, Replication)
DECL_PART_FACTORY(CreateNewReplication, TCreateReplication<TReplicationKind>)
DECL_PART_FACTORY(CreateNewTransfer, TCreateReplication<TTransferKind>)
DECL_PART_FACTORY(CreateAlterReplication, TAlterReplication<TReplicationKind>)
DECL_PART_FACTORY(CreateAlterTransfer, TAlterReplication<TTransferKind>)

ISubOperation::TPtr CreateDropReplication(TOperationId id, const TTxTransaction& tx, bool cascade) {
    return CreateDrop<TReplicationKind>(id, tx, cascade);
}

ISubOperation::TPtr CreateDropReplication(TOperationId id, TTxState::ETxState state, bool cascade) {
    return CreateDrop<TReplicationKind>(id, state, cascade);
}

ISubOperation::TPtr CreateDropTransfer(TOperationId id, const TTxTransaction& tx, bool cascade) {
    return CreateDrop<TTransferKind>(id, tx, cascade);
}

ISubOperation::TPtr CreateDropTransfer(TOperationId id, TTxState::ETxState state, bool cascade) {
    return CreateDrop<TTransferKind>(id, state, cascade);
}

} // namespace NKikimr::NSchemeShard
