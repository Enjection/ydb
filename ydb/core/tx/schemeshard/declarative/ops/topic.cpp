#include "topic_messages.h"
#include "topic_partitions.h"

#include <ydb/core/tx/schemeshard/common/validation.h>
#include <ydb/core/tx/schemeshard/declarative/declared.h>
#include <ydb/core/tx/schemeshard/schemeshard_pq_helpers.h>

#include <ydb/core/engine/mkql_proto.h>
#include <ydb/core/mind/hive/hive.h>
#include <ydb/core/persqueue/public/config.h>
#include <ydb/core/persqueue/public/partition_key_range/partition_key_range.h>
#include <ydb/core/persqueue/public/utils.h>
#include <ydb/core/scheme/scheme_tabledefs.h>

#include <ydb/services/lib/sharding/sharding.h>

#include <google/protobuf/util/message_differencer.h>

namespace NKikimr::NSchemeShard {

namespace {

using namespace NDecl;
using namespace NTopicPartitions;
using TConfig = NKikimrPQ::TPQTabletConfig;
using TAdded = TTopicInfo::TPartitionToAdd;

TRefusal Invalid(TString reason) {
    return {NKikimrScheme::StatusInvalidParameter, std::move(reason)};
}

TRefusal SchemeError(TString reason) {
    return {NKikimrScheme::StatusSchemeError, std::move(reason)};
}

// What a topic takes from its database.
struct TUsage {
    ui64 Topics = 0;
    ui64 Partitions = 0;
    PQGroupReserve Reserve{{}, 0};
};

void ChangeUsage(TChanges& changes, const TPathId& id, const TUsage& from, const TUsage& to) {
    const auto move = [](TSubDomainInfo& domain, const TUsage& from, const TUsage& to) {
        to.Topics > from.Topics
            ? domain.IncPQGroupsInside(to.Topics - from.Topics)
            : domain.DecPQGroupsInside(from.Topics - to.Topics);
        to.Partitions > from.Partitions
            ? domain.IncPQPartitionsInside(to.Partitions - from.Partitions)
            : domain.DecPQPartitionsInside(from.Partitions - to.Partitions);
        domain.UpdatePQReservedStorage(from.Reserve.Storage, to.Reserve.Storage);
    };
    changes.EditDomain(id,
        [&](TSubDomainInfo& domain) { move(domain, from, to); },
        [=](TSubDomainInfo& domain) { move(domain, to, from); });
    changes.AddGauge(COUNTER_STREAM_SHARDS_COUNT, i64(to.Partitions) - i64(from.Partitions));
    changes.AddGauge(COUNTER_STREAM_RESERVED_STORAGE, i64(to.Reserve.Storage) - i64(from.Reserve.Storage));
    changes.AddGauge(COUNTER_STREAM_RESERVED_THROUGHPUT, i64(to.Reserve.Throughput) - i64(from.Reserve.Throughput));
}

void SavePartitions(TChanges& changes, const TPathId& id) {
    changes.Rows([id](TSchemeShard& ss, NIceDb::TNiceDb& db) {
        for (const auto& [shard, tablet] : ss.Topics.at(id)->Shards) {
            for (const auto& partition : tablet->Partitions) {
                ss.PersistPersQueue(db, id, shard, *partition);
            }
        }
    });
}

TAutoPtr<TPartition> NewPartition(const TAdded& added, ui64 alterVersion, ui64 createVersion) {
    TAutoPtr<TPartition> partition = new TPartition();
    partition->PqId = added.PartitionId;
    partition->GroupId = added.GroupId;
    partition->KeyRange = added.KeyRange;
    partition->ParentPartitionIds.insert(added.ParentPartitionIds.begin(), added.ParentPartitionIds.end());
    partition->AlterVersion = alterVersion;
    partition->CreateVersion = createVersion;
    partition->CreationTimestamp = TInstant::Seconds(TAppData::TimeProvider->Now().Seconds());
    return partition;
}

struct TChannels {
    TChannelsBindings Balancer; // one database, no extra channels
    TChannelsBindings Partitions;
};

std::optional<TRefusal> ResolveChannels(const TCheckContext& c, const TConfig& config, TChannels& channels) {
    const auto domainId = c.Target.GetPathIdForDomain();
    if (!c.SS.ResolvePqChannels(0, domainId, channels.Balancer)) {
        return Invalid("Unable to construct channel binding for PQ with the storage pool");
    }
    const auto& profiles = config.GetPartitionConfig().GetExplicitChannelProfiles();
    if (profiles.empty()) {
        channels.Partitions = channels.Balancer;
        return {};
    }
    TVector<TStringBuf> kinds;
    for (const auto& profile : profiles) {
        kinds.push_back(profile.GetPoolKind());
    }
    if (!c.SS.ResolveChannelsByPoolKinds(kinds, domainId, channels.Partitions)) {
        return Invalid("Unable to construct channel binding for PersQueue with the storage pool");
    }
    TSchemeShard::SetPqChannelsParams(profiles, channels.Partitions);
    return {};
}

TError CheckProfiles(const TConfig& config) {
    const auto count = config.GetPartitionConfig().ExplicitChannelProfilesSize();
    if (count && (count < 3 || count > NHive::MAX_TABLET_CHANNELS)) {
        return TStringBuilder() << "ExplicitChannelProfiles has " << count << " channels, should be [3 .. "
            << NHive::MAX_TABLET_CHANNELS << "]";
    }
    return {};
}

TError CheckLifetime(const TConfig& config) {
    const auto seconds = config.GetPartitionConfig().GetLifetimeSeconds();
    if (seconds <= 0 || ui32(seconds) > TSchemeShard::MaxPQLifetimeSeconds) {
        return TStringBuilder() << "Invalid retention period: specified: " << seconds << "s, min: 1s, max: "
            << TSchemeShard::MaxPQLifetimeSeconds << "s";
    }
    return {};
}

TError CheckWriteSpeed(const TConfig& config) {
    const auto speed = config.GetPartitionConfig().GetWriteSpeedInBytesPerSecond();
    if (speed > TSchemeShard::MaxPQWriteSpeedPerPartition) {
        return TStringBuilder() << "Invalid write speed: specified: " << speed << "bps, max: "
            << TSchemeShard::MaxPQWriteSpeedPerPartition << "bps";
    }
    return {};
}

TError CheckStrategy(const TConfig& config) {
    const auto& strategy = config.GetPartitionStrategy();
    if (strategy.GetMaxPartitionCount() < strategy.GetMinPartitionCount()) {
        return TStringBuilder() << "Invalid min and max partition count specified: "
            << strategy.GetMinPartitionCount() << " > " << strategy.GetMaxPartitionCount();
    }
    return {};
}

void SetConfig(TTopicInfo& topic, const TConfig& config) {
    Y_PROTOBUF_SUPPRESS_NODISCARD config.SerializeToString(&topic.TabletConfig);
}

// Unsent messages are kept for the whole request, see NStep::TAsk.
TPipeMessageId Cookie(TOperationId id, const TShardIdx& shard) {
    return {ui64(id.GetSubTxId()), ui64(shard.GetLocalId())};
}

// The topic tablets prepare a transaction. The balancer takes its config at once.
struct TConfigureTablets {
    static constexpr auto State = TTxState::ConfigureParts;

    class TState : public NStep::TBase {
        bool Ready(TTabletId tabletId, TStepId minStep, TOperationContext& context) {
            auto& tx = *context.SS->FindTx(Id);
            const auto shard = context.SS->GetShardIdx(tabletId);
            if (!tx.ShardsInProgress.erase(shard)) {
                return false; // a repeat
            }
            context.OnComplete.UnbindMsgFromPipe(Id, tabletId, Cookie(Id, shard));

            TChanges changes(context, Id);
            if (tx.MinStep < minStep) {
                tx.MinStep = minStep;
                changes.Rows([id = Id, minStep](TSchemeShard& ss, NIceDb::TNiceDb& db) { ss.PersistTxMinStep(db, id, minStep); });
            }
            changes.Commit();
            return tx.ShardsInProgress.empty() && GoNext(context);
        }

    public:
        TState(TOperationId id, TTxState::ETxState next) : TBase("TConfigureTablets", id, next) {}

        using TBase::HandleReply;

        bool ProgressState(TOperationContext& context) override {
            auto& tx = *context.SS->FindTx(Id);
            auto& topic = *context.SS->Topics.at(tx.TargetPathId);
            const NPQState::TConfigMessages messages(*context.SS, Id, tx);

            for (const auto& shard : tx.Shards) {
                const auto tabletId = context.SS->ShardInfos.at(shard.Idx).TabletID;
                if (shard.TabletType == ETabletType::PersQueue) {
                    context.OnComplete.BindMsgToPipe(Id, tabletId, Cookie(Id, shard.Idx),
                        TEvPersQueue::TEvProposeTransaction::EventType, messages.ForTablet(shard.Idx));
                } else {
                    topic.BalancerTabletID = tabletId;
                    topic.AlterData->BalancerTabletID = tabletId;
                    topic.AlterData->BalancerShardIdx = shard.Idx;
                    context.OnComplete.BindMsgToPipe(Id, tabletId, Cookie(Id, shard.Idx), messages.ForBalancer().Release());
                }
            }
            tx.ClearShardsInProgress();
            tx.UpdateShardsInProgress();
            return false;
        }

        bool HandleReply(TEvPersQueue::TEvProposeTransactionResult::TPtr& ev, TOperationContext& context) override {
            const auto& record = ev->Get()->Record;
            return record.GetStatus() == NKikimrPQ::TEvProposeTransactionResult::PREPARED
                && Ready(TTabletId(record.GetOrigin()), TStepId(record.GetMinStep()), context);
        }

        bool HandleReply(TEvPersQueue::TEvUpdateConfigResponse::TPtr& ev, TOperationContext& context) override {
            const auto& record = ev->Get()->Record;
            if (record.GetStatus() != NKikimrPQ::OK) { // busy: it answers again when it is ready
                LOG_ERROR_S(context.Ctx, NKikimrServices::FLAT_TX_SCHEMESHARD, "Operation " << Id << ", balancer "
                    << record.GetOrigin() << " has not taken the config: " << record.ShortDebugString());
                return false;
            }
            return Ready(TTabletId(record.GetOrigin()), TStepId(0), context);
        }
    };

    template <class TPart, TTxState::ETxState Next>
    static TSubOperationState::TPtr Make(TOperationId id) {
        return MakeHolder<TState>(id, Next);
    }
};

// The topic tablets execute the plan step too. The part ends when it has the plan step and the reports of all of them.
struct TPlanWithTablets {
    static constexpr auto State = TTxState::Propose;

    template <class TPart>
    class TState : public NStep::TBase {
        bool Executed(TTabletId tabletId, TOperationContext& context) {
            const auto shard = context.SS->GetShardIdx(tabletId);
            if (!context.SS->FindTx(Id)->ShardsInProgress.erase(shard)) {
                return false; // a repeat
            }
            context.OnComplete.UnbindMsgFromPipe(Id, tabletId, Cookie(Id, shard));
            return TryFinish(context);
        }

        bool TryFinish(TOperationContext& context) {
            const auto& tx = *context.SS->FindTx(Id);
            if (!Asked || !tx.ShardsInProgress.empty() || tx.PlanStep == InvalidStepId) {
                return false;
            }
            TChanges changes(context, Id);
            TStepContext step(context, Id, changes, tx.PlanStep);
            TPart::PlanStep(step);
            changes.Commit();
            return GoNext(context);
        }

        bool Asked = false;

    public:
        TState(TOperationId id, TTxState::ETxState next) : TBase("TPlanWithTablets", id, next) {}

        using TBase::HandleReply;

        bool ProgressState(TOperationContext& context) override {
            auto& tx = *context.SS->FindTx(Id);
            tx.ClearShardsInProgress();
            TSet<TTabletId> tablets;
            for (const auto& shard : tx.Shards) {
                if (shard.TabletType != ETabletType::PersQueue) {
                    continue;
                }
                const auto tabletId = context.SS->ShardInfos.at(shard.Idx).TabletID;
                tablets.insert(tabletId);
                tx.ShardsInProgress.insert(shard.Idx);
                // After a restart of SchemeShard the tablet learns the new recipient of its report.
                context.OnComplete.BindMsgToPipe(Id, tabletId, Cookie(Id, shard.Idx),
                    new TEvPersQueue::TEvProposeTransactionAttach(ui64(tabletId), ui64(Id.GetTxId())));
            }
            Asked = true;
            context.OnComplete.ProposeToCoordinator(Id, tx.TargetPathId, tx.MinStep, tablets);
            return false;
        }

        bool HandleReply(TEvPersQueue::TEvProposeTransactionResult::TPtr& ev, TOperationContext& context) override {
            const auto& record = ev->Get()->Record;
            return record.GetStatus() == NKikimrPQ::TEvProposeTransactionResult::COMPLETE
                && Executed(TTabletId(record.GetOrigin()), context);
        }

        // No data: the tablet has executed the transaction and forgotten it.
        bool HandleReply(TEvDataShard::TEvProposeTransactionAttachResult::TPtr& ev, TOperationContext& context) override {
            const auto& record = ev->Get()->Record;
            return record.GetStatus() == NKikimrProto::NODATA
                && Executed(TTabletId(record.GetTabletId()), context);
        }

        bool HandleReply(TEvPrivate::TEvOperationPlan::TPtr& ev, TOperationContext& context) override {
            const auto step = TStepId(ev->Get()->StepId);
            context.SS->FindTx(Id)->PlanStep = step;
            TChanges changes(context, Id);
            changes.Rows([id = Id, step](TSchemeShard& ss, NIceDb::TNiceDb& db) { ss.PersistTxPlanStep(db, id, step); });
            changes.Commit();
            return TryFinish(context);
        }
    };

    template <class TPart, TTxState::ETxState Next>
    static TSubOperationState::TPtr Make(TOperationId id) {
        return MakeHolder<TState<TPart>>(id, Next);
    }
};

struct TNewTopic {
    TTopicInfo::TPtr Topic;
    TConfig Config;
    TChannels Channels;
};

struct TCreateTopic {
    static constexpr TPartDesc Desc{
        .Name = "TCreatePQ",
        .Type = TTxState::TxCreatePQGroup,
        .Kind = EKind::Create,
        .Target = NKikimrSchemeOp::EPathTypePersQueueGroup,
    };
    using TObject = TTopicInfo;
    using TSteps = TChain<
        NStep::TCreateShards,
        TConfigureTablets,
        TPlanWithTablets,
        NStep::TDone>;

    static TString Name(const TTxTransaction& tx) {
        return tx.GetCreatePersQueueGroup().GetName();
    }

    static void ParentRule(const TCheckContext& c, const TPath::TChecker& checks) {
        checks
            .NotUnderDomainUpgrade()
            .IsAtLocalSchemeShard()
            .IsResolved()
            .NotDeleted()
            .NotUnderDeleting()
            .FailOnRestrictedCreateInTempZone();
        if (checks && c.Parent->IsCdcStream()) {
            checks
                .IsUnderCreating(NKikimrScheme::StatusNameConflict)
                .IsUnderTheSameOperation(c.Id.GetTxId());
        } else if (checks) {
            checks
                .IsCommonSensePath()
                .IsLikeDirectory();
        }
    }

    static TChecked<TNewTopic> Check(const TCheckContext& c) {
        const auto& op = c.Tx.GetCreatePersQueueGroup();
        TNewTopic data;
        data.Topic = new TTopicInfo();
        data.Config = op.GetPQTabletConfig();
        auto& topic = *data.Topic;

        if (auto refusal = CheckRequest(op, topic)) {
            return *refusal;
        }
        const ui32 count = op.GetTotalGroupCount();
        topic.MaxPartsPerTablet = op.HasPartitionPerTablet() ? op.GetPartitionPerTablet() : TSchemeShard::DefaultPQTabletPartitionsCount;
        topic.NextPartitionId = count;
        topic.TotalGroupCount = count;
        topic.TotalPartitionCount = count;
        topic.ActivePartitionCount = count;

        // Before the list of partitions: the request can ask for billions of them.
        const auto checks = c.Target.Check();
        const ui64 shards = topic.ExpectedShardCount() + 1;
        checks
            .ShardsLimit(shards)
            .PathShardsLimit(shards)
            .PQPartitionsLimit(count)
            .PQReservedStorageLimit(PQGroupReserve(data.Config, count).Storage);
        if (!checks) {
            return TRefusal::From(checks);
        }

        if (auto refusal = MakePartitions(op, topic)) {
            return *refusal;
        }
        data.Config.ClearPartitionIds();
        data.Config.ClearPartitions();
        if (TString error; !CheckPersQueueConfig(data.Config, false, &error)) {
            return SchemeError(error);
        }
        NPQState::FillDatabase(*c.Raw(), data.Config);
        if (c.Parent->IsCdcStream()) {
            if (auto error = CheckStream(c, data)) {
                return Invalid(*error);
            }
        }
        if (auto refusal = ResolveChannels(c, data.Config, data.Channels)) {
            return *refusal;
        }
        return data;
    }

    static void Apply(TApplyContext& c, TNewTopic& data) {
        auto& config = data.Config;
        if (AppData()->FeatureFlags.GetEnableTopicSourceIdMappingById()) {
            // The id is the key of the source id mapping. A federation topic brings its own.
            if (AppData()->PQConfig.GetTopicsAreFirstClassCitizen() && !config.HasId()) {
                config.MutableId()->SetId(c.PathId().LocalPathId);
                config.MutableId()->SetOwnerId(c.SS.TabletID());
            }
            if (config.HasId() && !config.GetId().HasTxStep()) {
                config.MutableId()->SetTxStep(0); // a new topic has no mapping by name
            }
        }
        SetConfig(*data.Topic, config);

        // Until the plan step the topic is empty, all but its tablets is in the alter.
        TTopicInfo::TPtr topic = new TTopicInfo();
        const auto& alter = topic->AlterData = data.Topic;
        TVector<TShardIdx> shards;
        for (ui32 i = 0; i < alter->ExpectedShardCount(); ++i) {
            shards.push_back(c.Changes.CreateShard(*c.TxState,
                TShardInfo::PersQShardInfo(c.Id.GetTxId(), c.PathId()).WithBindedChannels(data.Channels.Partitions)));
        }
        alter->BalancerShardIdx = c.Changes.CreateShard(*c.TxState,
            TShardInfo::PQBalancerShardInfo(c.Id.GetTxId(), c.PathId()).WithBindedChannels(data.Channels.Balancer));

        // The load counts partitions with a version up to the version of the alter, which is 0.
        for (const auto& added : alter->PartitionsToAdd) {
            alter->AddPartition(shards[added.PartitionId / alter->MaxPartsPerTablet], NewPartition(added, 0, 1).Release());
        }
        topic->Shards.swap(alter->Shards);
        c.Changes.Create(c.PathId(), topic);
        SavePartitions(c.Changes, c.PathId());
        ChangeUsage(c.Changes, c.PathId(), {}, {1, alter->TotalPartitionCount, PQGroupReserve(config, alter->TotalPartitionCount)});

        if (c.Parent->IsCdcStream()) { // the topic gets its sources from the partitions of the table
            for (const auto& split : c.SS.Tables.at(c.Parent->ParentPathId)->GetSplitOpsInFlight()) {
                c.OnComplete.Dependence(split.GetTxId(), c.Id.GetTxId());
            }
        }
    }

    static void OnPlan(TStepContext& c) {
        c.Changes.Edit<TTopicInfo>(c.PathId()).FinishAlter();
    }

private:
    static std::optional<TRefusal> CheckRequest(const TDescription& op, TTopicInfo& topic) {
        const auto& config = op.GetPQTabletConfig();
        const ui32 count = op.GetTotalGroupCount();
        if (op.PartitionsToDeleteSize()) {
            return SchemeError("trying to delete partitions from not created PQGroup");
        }
        if (op.PartitionsToAddSize()) {
            return SchemeError("creating topic with providing of partitions count is forbidden");
        }
        if (!count) {
            return Invalid("Invalid total partition count specified: 0");
        }
        if (config.HasPartitionStrategy()) {
            if (auto error = CheckStrategy(config)) {
                return Invalid(*error);
            }
        }
        if (!op.HasPQTabletConfig()) {
            return SchemeError("No PQTabletConfig specified");
        }
        if (auto error = CheckWriteSpeed(config)) {
            return Invalid(*error);
        }
        if (auto error = CheckLifetime(config)) {
            return Invalid(*error);
        }
        if (config.PartitionKeySchemaSize()) {
            if (op.PartitionBoundariesSize() != count - 1) {
                return Invalid(TStringBuilder() << "Partition count and partition boundaries size mismatch: "
                    << op.PartitionBoundariesSize() << ", " << count);
            }
            if (TString error; !topic.FillKeySchema(config, error)) {
                return SchemeError(TStringBuilder() << "Invalid key schema: " << error);
            }
            for (size_t i = 0; config.GetSplitByPartitionKey() && i < topic.KeySchema.size(); ++i) {
                if (!IsAllowedKeyType(topic.KeySchema[i])) {
                    return SchemeError(TStringBuilder() << "Key column " << config.GetPartitionKeySchema(i).GetName()
                        << " has type " << NScheme::TypeName(topic.KeySchema[i]) << " that is not allowed with SplitByPartitionKey");
                }
            }
        } else if (op.PartitionBoundariesSize()) {
            return Invalid("Missing key schema with specified partition boundaries");
        } else if (config.GetSplitByPartitionKey()) {
            return Invalid("Missing key schema with SplitByPartitionKey");
        }
        if (const ui32 perTablet = op.GetPartitionPerTablet();
            op.HasPartitionPerTablet() && (!perTablet || perTablet > TSchemeShard::MaxPQTabletPartitionsCount))
        {
            return SchemeError(TStringBuilder() << "Invalid partition per tablet count specified: " << perTablet);
        }
        if (auto error = CheckProfiles(config)) {
            return Invalid(*error);
        }
        return {};
    }

    static std::optional<TRefusal> MakePartitions(const TDescription& op, TTopicInfo& topic) {
        const ui32 count = topic.TotalPartitionCount;
        const bool byBoundaries = op.PartitionBoundariesSize();
        const bool byHash = !byBoundaries && count > 1 && NPQ::SplitMergeEnabled(op.GetPQTabletConfig());

        TMaybe<TString> from;
        for (ui32 i = 0; i < count; ++i) {
            TMaybe<TString> to;
            if (byBoundaries && i + 1 < count) {
                TString bound;
                if (auto refusal = MakeBound(op, topic.KeySchema, i, from, bound)) {
                    return refusal;
                }
                to = bound;
            } else if (byHash && i + 1 < count) {
                to = NPQ::AsKeyBound(NDataStreams::V1::RangeFromShardNumber(i, count).End);
            }
            topic.PartitionsToAdd.emplace_back(i, i + 1, byBoundaries || byHash
                ? MakeMaybe(TKeyRange{.FromBound = from, .ToBound = to})
                : Nothing());
            from = to;
        }
        return {};
    }

    static std::optional<TRefusal> MakeBound(const TDescription& op, const TTopicInfo::TKeySchema& types, ui32 i,
        const TMaybe<TString>& previous, TString& bound)
    {
        TVector<TCell> cells;
        TVector<TString> memory;
        TString error;
        if (!NMiniKQL::CellsFromTuple(nullptr, op.GetPartitionBoundaries(i), types, {}, false, cells, error, memory)) {
            return SchemeError(TStringBuilder() << "Invalid partition boundary at position: " << i << ", error: " << error);
        }
        cells.resize(types.size()); // the rest are nulls
        if (op.GetPQTabletConfig().GetSplitByPartitionKey()) {
            if (!NValidation::IsValidTableKey(cells, types)) {
                return SchemeError(TStringBuilder() << "Invalid partition boundary at position: " << i);
            }
            const auto lower = previous ? TSerializedCellVec(*previous) : TSerializedCellVec(TVector<TCell>(types.size()));
            if (CompareTypedCellVectors(lower.GetCells().data(), cells.data(), types.data(), types.size()) >= 0) {
                return Invalid(TStringBuilder()
                    << "Partition boundaries must be strictly increasing and greater than the all-NULL key, position: " << i);
            }
        }
        bound = TSerializedCellVec::Serialize(cells);
        return {};
    }

    static TError CheckStream(const TCheckContext& c, const TNewTopic& data) {
        const auto stream = c.SS.CdcStreams.at(c.Parent->PathId);
        const auto mode = (stream->AlterData ? stream->AlterData : stream)->PartitioningMode;
        const bool byKey = mode == NKikimrSchemeOp::ECdcStreamPartitioningModeKeyRange;
        if (byKey != data.Config.GetSplitByPartitionKey()) {
            return "SplitByPartitionKey must match the key range partitioning mode of the CDC stream";
        }
        if (byKey) {
            const auto table = c.SS.Tables.at(c.Parent->ParentPathId);
            TTopicInfo::TKeySchema types;
            for (const auto id : table->KeyColumnIds) {
                types.push_back(table->Columns.at(id).PType);
            }
            if (data.Topic->KeySchema != types) {
                return "PartitionKeySchema must match the key columns of the CDC stream table";
            }
        }
        return {};
    }
};

struct TChangedTopic {
    TTopicInfo::TPtr Alter;
    TConfig Old;
    TConfig New;
    TChannels Channels;
};

struct TAlterTopic {
    static constexpr TPartDesc Desc{
        .Name = "TAlterPQ",
        .Type = TTxState::TxAlterPQGroup,
        .Kind = EKind::Alter,
        .Target = NKikimrSchemeOp::EPathTypePersQueueGroup,
    };
    using TObject = TTopicInfo;
    using TSteps = TCreateTopic::TSteps;

    static void Resolve(TCheckContext& c) {
        const auto& alter = c.Tx.GetAlterPersQueueGroup();
        c.Target = alter.HasPathId()
            ? c.Resolve(c.SS.MakeLocalId(alter.GetPathId()))
            : c.Resolve(c.Tx.GetWorkingDir()).Dive(alter.GetName());
        if (c.Target.IsResolved() && !c.Target.Base()->IsRoot()) {
            c.Parent = c.Target.Parent();
        }
    }

    static void TargetRule(const TCheckContext& c, const TPath::TChecker& checks) {
        checks
            .NotEmpty()
            .NotUnderDomainUpgrade()
            .IsAtLocalSchemeShard()
            .IsResolved()
            .NotDeleted()
            .IsPQGroup()
            .NotUnderOperation();
        if (!c.Tx.GetAllowAccessToPrivatePaths() && !c.Tx.GetInternal()) {
            checks.IsCommonSensePath();
        }
    }

    static TChecked<TChangedTopic> Check(const TCheckContext& c) {
        const auto& request = c.Tx.GetAlterPersQueueGroup();
        const auto& topic = *c.SS.Topics.at(c.Target->PathId);
        if (!topic.AlterVersion) {
            return TRefusal{NKikimrScheme::StatusMultipleModifications, "PQGroup is not created yet"};
        }
        if (topic.AlterData) {
            return TRefusal{NKikimrScheme::StatusMultipleModifications, "There's another Alter in flight"};
        }

        TChangedTopic data;
        data.Alter = new TTopicInfo();
        data.Old = topic.GetTabletConfig();
        data.New = data.Old;
        if (auto error = CheckChange(topic, data.Old, request)) {
            return Invalid(*error);
        }
        if (auto error = MakeConfig(c, request, data)) {
            return Invalid(*error);
        }
        if (auto error = CheckPartitionList(data.Old, request, *data.Alter)) {
            return Invalid(*error);
        }
        if (auto refusal = CheckStream(c, data)) {
            return *refusal;
        }

        const bool wasSplitMerge = NPQ::SplitMergeEnabled(data.Old);
        THashSet<ui32> parents;
        if (auto refusal = MakePartitions(c, topic, data, wasSplitMerge, parents)) {
            return *refusal;
        }
        if (auto refusal = CheckLimits(c, topic, data, parents.size())) {
            return *refusal;
        }
        if (auto refusal = ResolveChannels(c, data.New, data.Channels)) {
            return *refusal;
        }
        return data;
    }

    static void Apply(TApplyContext& c, TChangedTopic& data) {
        auto& topic = c.Changes.Edit<TTopicInfo>(c.PathId());
        ChangeUsage(c.Changes, c.PathId(), Usage(topic, data.Old), {1, data.Alter->TotalPartitionCount,
            PQGroupReserve(data.New, data.Alter->ActivePartitionCount)});
        topic.PrepareAlter(data.Alter);
        UseShards(c, topic, data.Channels);
        AddPartitions(topic);

        if (!NPQ::SplitMergeEnabled(data.Old) && NPQ::SplitMergeEnabled(data.New)) {
            DivideKeySpace(topic);
        }
        for (const auto& [id, range] : data.Alter->KeyRangesToChange) {
            topic.Partitions.at(id)->KeyRange = range;
        }
        SavePartitions(c.Changes, c.PathId());
        c.Changes.Publish(c.PathId());
    }

    static void OnPlan(TStepContext& c) {
        auto& topic = c.Changes.Edit<TTopicInfo>(c.PathId());
        auto& alter = *topic.AlterData;
        alter.KeySchema = topic.KeySchema; // it cannot change, and a loaded alter without config has none
        if (auto config = alter.GetTabletConfig(); config.HasId() && !config.GetId().HasTxStep()) {
            config.MutableId()->SetTxStep(ui64(c.Step)); // writers look for the old mapping by name up to this step
            SetConfig(alter, config);
        }
        topic.FinishAlter();
    }

private:
    static TUsage Usage(const TTopicInfo& topic, const TConfig& config) {
        return {1, topic.Partitions.size(), PQGroupReserve(config, CountActive(topic))};
    }

    static TError CheckChange(const TTopicInfo& topic, const TConfig& old, const TDescription& alter) {
        const auto& config = alter.GetPQTabletConfig();
        const auto& strategy = config.GetPartitionStrategy();
        const bool newStrategy = config.HasPartitionStrategy();
        const bool splitMerge = NPQ::SplitMergeEnabled(old) && (!newStrategy || NPQ::SplitMergeEnabled(config));
        const bool byKey = old.GetSplitByPartitionKey();
        const bool changesGraph = alter.MergeSize() || alter.SplitSize() || alter.RootPartitionBoundariesSize();

        if (!splitMerge && changesGraph) {
            return "Split and merge operations disabled";
        }
        if (byKey && (alter.RootPartitionBoundariesSize() || (strategy.HasPartitionStrategyType()
            && strategy.GetPartitionStrategyType() != old.GetPartitionStrategy().GetPartitionStrategyType())))
        {
            return "Root partition bounds and the strategy of a topic split by partition key cannot change";
        }
        if (auto error = NTopicPartitions::CheckRequest(alter, byKey)) {
            return error;
        }
        if (alter.HasTotalGroupCount()) {
            if (old.PartitionKeySchemaSize()) {
                return "Cannot change partition count. Use split/merge instead";
            }
            if (!alter.GetTotalGroupCount()) {
                return "Invalid total groups count specified: 0";
            }
        }
        if (newStrategy && NPQ::SplitMergeEnabled(config)) {
            if (auto error = CheckStrategy(config)) {
                return error;
            }
            if (!byKey && strategy.GetMinPartitionCount() > topic.ActivePartitionCount) {
                if (changesGraph) {
                    return "Can't increase active partitions and Split/Merge or change root boundaries at the same time";
                }
                if (!NPQ::SplitMergeEnabled(old) && topic.ActivePartitionCount != 1) {
                    return "Can't icrease active partitions and enable Split/Merge strategy at the same time";
                }
            }
        }
        if (alter.HasPartitionPerTablet()) {
            const ui32 count = alter.GetPartitionPerTablet();
            // A stored value can be older than the limit.
            if (!count || (count > TSchemeShard::MaxPQTabletPartitionsCount && count != topic.MaxPartsPerTablet)) {
                return TStringBuilder() << "Invalid partition per tablet count specified: " << count;
            }
        }
        return {};
    }

    // The config of the request with everything that it cannot change or has left out.
    static TError MakeConfig(const TCheckContext& c, const TDescription& alter, TChangedTopic& data) {
        if (!alter.HasPQTabletConfig()) {
            return {};
        }
        const auto& old = data.Old;
        auto& config = data.New;
        config = alter.GetPQTabletConfig();
        config.ClearPartitionIds();
        config.ClearPartitions();
        if (TString error; !CheckPersQueueConfig(config, false, &error)) {
            return error;
        }

        auto& partition = *config.MutablePartitionConfig();
        if (!partition.HasLifetimeSeconds()) {
            partition.SetLifetimeSeconds(old.GetPartitionConfig().GetLifetimeSeconds());
        } else if (auto error = CheckLifetime(config)) {
            return error;
        }
        const auto oldProfiles = old.GetPartitionConfig().ExplicitChannelProfilesSize();
        if (!partition.ExplicitChannelProfilesSize()) {
            *partition.MutableExplicitChannelProfiles() = old.GetPartitionConfig().GetExplicitChannelProfiles();
        } else if (auto error = CheckProfiles(config)) {
            return error;
        } else if (partition.ExplicitChannelProfilesSize() < oldProfiles) {
            return TStringBuilder() << "ExplicitChannelProfiles has " << partition.ExplicitChannelProfilesSize()
                << " channels, should be at least " << oldProfiles << " (current config)";
        }

        if (config.PartitionKeySchemaSize()) {
            return "Cannot change key schema";
        }
        if (!config.HasPartitionStrategy() && old.HasPartitionStrategy()) {
            *config.MutablePartitionStrategy() = old.GetPartitionStrategy();
        }
        if (NPQ::SplitMergeEnabled(old) && !NPQ::SplitMergeEnabled(config)) {
            return "Can`t disable auto partitioning.";
        }

        NPQState::FillDatabase(*c.Raw(), config);
        if (config.HasOffloadConfig()) {
            auto& backup = *config.MutableOffloadConfig()->MutableIncrementalBackup();
            const auto target = c.Resolve(backup.GetDstPath());
            if (!target.IsResolved()) {
                return TStringBuilder() << "Offload destination does not exist: " << backup.GetDstPath();
            }
            target->PathId.ToProto(backup.MutableDstPathId());
        }
        if (IsManaged(c, old)) {
            if (config.HasReplicationSourceConsumer() && config.GetReplicationSourceConsumer() != old.GetReplicationSourceConsumer()) {
                return "Cannot change the replication source consumer of a managed CDC topic";
            }
            config.SetReplicationSourceConsumer(old.GetReplicationSourceConsumer());
        }

        if (old.HasId()) {
            *config.MutableId() = old.GetId();
        } else if (config.HasId() && AppData()->FeatureFlags.GetEnableTopicSourceIdMappingById()
            && !AppData()->PQConfig.GetTopicsAreFirstClassCitizen())
        {
            config.MutableId()->ClearTxStep(); // a federation topic gets its id now, OnPlan adds the step
        } else {
            config.ClearId();
        }
        *config.MutablePartitionKeySchema() = old.GetPartitionKeySchema();
        config.ClearSplitByPartitionKey();
        if (old.GetSplitByPartitionKey()) {
            config.SetSplitByPartitionKey(true);
        }
        SetConfig(*data.Alter, config);
        return {};
    }

    static TError CheckPartitionList(const TConfig& old, const TDescription& alter, TTopicInfo& result) {
        const bool splitMerge = NPQ::SplitMergeEnabled(old);
        if (alter.PartitionsToDeleteSize()) {
            return "deletion of partitions is not supported yet";
        }
        if (alter.PartitionsToAddSize()) {
            if (old.PartitionKeySchemaSize() || splitMerge) {
                return "Cannot change partition count. Use split/merge instead";
            }
            if (alter.HasTotalGroupCount()) {
                return "providing TotalGroupCount and PartitionsToAdd at the same time is forbidden";
            }
        }
        THashSet<ui32> ids;
        for (const auto& added : alter.GetPartitionsToAdd()) {
            if (!ids.insert(added.GetPartitionId()).second) {
                return TStringBuilder() << "providing partition " << added.GetPartitionId() << " several times in PartitionsToAdd is forbidden";
            }
            result.PartitionsToAdd.emplace_back(added.GetPartitionId(), added.GetGroupId());
        }
        if (alter.HasBootstrapConfig()) {
            return "Bootstrap config can be passed only upon creation";
        }
        return {};
    }

    static bool IsManaged(const TCheckContext& c, const TConfig& config) {
        return c.Parent.IsCdcStream() && !config.GetReplicationSourceConsumer().empty();
    }

    // Replication owns the topic of a changefeed that has a source consumer.
    static std::optional<TRefusal> CheckStream(const TCheckContext& c, const TChangedTopic& data) {
        if (!c.Parent.IsCdcStream()) {
            return {};
        }
        const auto& request = c.Tx.GetAlterPersQueueGroup();
        const auto& stream = *c.SS.CdcStreams.at(c.Parent->PathId);
        const auto precondition = [](TString reason) { return TRefusal{NKikimrScheme::StatusPreconditionFailed, std::move(reason)}; };
        if (request.MergeSize() && data.Old.GetSplitByPartitionKey() && stream.SchemaChanges) {
            return precondition("Partitions of a key range CDC topic with schema changes cannot be merged");
        }

        const auto& before = data.Old.GetPartitionConfig();
        const auto& after = data.New.GetPartitionConfig();
        const bool stopped = !before.HasMirrorFrom() && !after.HasMirrorFrom();
        const bool managed = IsManaged(c, data.Old);
        const bool attach = !managed && !request.GetPQTabletConfig().GetReplicationSourceConsumer().empty();
        const bool mirror = managed && !stopped
            && (c.Tx.HasExpectedReplicationOwnerPathId()
                || before.HasMirrorFrom() != after.HasMirrorFrom()
                || !google::protobuf::util::MessageDifferencer::Equals(before.GetMirrorFrom(), after.GetMirrorFrom()));
        if (!attach && !mirror) {
            return {};
        }

        const auto tablePath = c.Parent.Parent();
        const auto checks = tablePath.Check();
        checks
            .NotEmpty()
            .IsResolved()
            .IsAtLocalSchemeShard()
            .NotDeleted()
            .IsTable()
            .NotUnderOperation();
        if (!checks) {
            return TRefusal::From(checks);
        }
        const auto& replication = c.SS.Tables.at(tablePath->PathId)->ReplicationConfig();
        const auto owner = TPathId::FromProto(c.Tx.GetExpectedReplicationOwnerPathId());
        if (!c.Tx.GetInternal() || !owner.OwnerId || !owner.LocalPathId
            || !replication.HasOwnerPathId() || TPathId::FromProto(replication.GetOwnerPathId()) != owner
            || replication.GetMode() != NKikimrSchemeOp::TTableReplicationConfig::REPLICATION_MODE_READ_ONLY
            || stream.State != NKikimrSchemeOp::ECdcStreamStateDisabled)
        {
            return precondition("Managed CDC attachment and mirroring require a Disabled stream and the current replica table owner");
        }
        if (attach && (stream.ResolvedTimestamps != TDuration::Zero() || stream.SchemaChanges)) {
            return precondition("Managed CDC attachment does not support partition heartbeats or schema changes");
        }
        if (attach && !stopped) {
            return precondition("Managed CDC attachment requires a stopped topic");
        }
        return {};
    }

    static std::optional<TRefusal> MakePartitions(const TCheckContext& c, const TTopicInfo& topic, TChangedTopic& data,
        bool splitMerge, THashSet<ui32>& parents)
    {
        const auto& request = c.Tx.GetAlterPersQueueGroup();
        auto& alter = *data.Alter;
        alter.MaxPartsPerTablet = request.HasPartitionPerTablet() ? request.GetPartitionPerTablet() : topic.MaxPartsPerTablet;
        // A topic with autopartitioning ignores the total count.
        alter.TotalGroupCount = request.HasTotalGroupCount() && !splitMerge ? request.GetTotalGroupCount() : topic.TotalGroupCount;
        if (alter.TotalGroupCount < topic.TotalGroupCount) {
            return Invalid(TStringBuilder() << "Invalid total groups count specified: " << alter.TotalGroupCount
                << " vs " << topic.TotalGroupCount << " (current)");
        }

        // Before the list of partitions: the request can ask for billions of them.
        const ui64 more = alter.TotalGroupCount - topic.TotalGroupCount;
        const auto checks = c.Target.Check();
        checks.PQPartitionsLimit(more + (splitMerge ? MissingPartitions(topic, request, data.Old.GetSplitByPartitionKey()) : 0));
        if (!checks) {
            return TRefusal::From(checks);
        }
        if (splitMerge) {
            if (auto error = PlanSplitMerge(topic, data.Old, request, alter, parents)) {
                return Invalid(*error);
            }
        }
        for (ui32 i = 0; i < more; ++i) {
            alter.PartitionsToAdd.emplace_back(topic.NextPartitionId + i, topic.TotalGroupCount + 1 + i);
        }

        THashSet<ui32> ids;
        alter.NextPartitionId = topic.NextPartitionId;
        for (const auto& added : alter.PartitionsToAdd) {
            if (topic.Partitions.contains(added.PartitionId) || !ids.insert(added.PartitionId).second) {
                return SchemeError(TStringBuilder() << "Partition already exists: " << added.PartitionId);
            }
            if (!added.GroupId || added.GroupId > alter.TotalGroupCount) {
                return Invalid(TStringBuilder() << "Invalid partition group id " << added.GroupId << " vs " << topic.TotalGroupCount);
            }
            alter.NextPartitionId = Max(alter.NextPartitionId, added.PartitionId + 1);
        }
        alter.TotalPartitionCount = topic.Partitions.size() + alter.PartitionsToAdd.size();
        alter.ActivePartitionCount = CountActiveAfter(topic, alter.PartitionsToAdd);
        if (!alter.ActivePartitionCount || alter.ActivePartitionCount > alter.TotalPartitionCount) {
            return Invalid(TStringBuilder() << "Invalid active partition count: " << alter.ActivePartitionCount
                << " vs total: " << alter.TotalPartitionCount);
        }
        if (alter.MaxPartsPerTablet < topic.MaxPartsPerTablet) {
            return Invalid(TStringBuilder() << "Invalid partition per tablet count specified: " << alter.MaxPartsPerTablet
                << " vs " << topic.MaxPartsPerTablet << " (current)");
        }
        return {};
    }

    static std::optional<TRefusal> CheckLimits(const TCheckContext& c, const TTopicInfo& topic, const TChangedTopic& data, size_t parents) {
        const auto& alter = *data.Alter;
        // A stored value can be older than the limit.
        if (data.New.GetPartitionConfig().GetWriteSpeedInBytesPerSecond() != data.Old.GetPartitionConfig().GetWriteSpeedInBytesPerSecond()) {
            if (auto error = CheckWriteSpeed(data.New)) {
                return Invalid(*error);
            }
        }
        const ui64 shards = MissingShards(topic, alter) + !topic.HasBalancer();
        // The data of split and merged partitions stays until its retention ends.
        const ui64 before = PQGroupReserve(data.Old, CountActive(topic), topic.Stats.DataSize).Storage;
        const ui64 after = PQGroupReserve(data.New, alter.ActivePartitionCount + parents).Storage;
        const auto checks = c.Target.Check();
        checks
            .ShardsLimit(shards)
            .PathShardsLimit(shards)
            .PQPartitionsLimit(alter.PartitionsToAdd.size())
            .PQReservedStorageLimit(after > before ? after - before : 0);
        return checks ? std::nullopt : std::make_optional(TRefusal::From(checks));
    }

    static ui64 MissingShards(const TTopicInfo& topic, const TTopicInfo& alter) {
        const ui64 expected = alter.ExpectedShardCount();
        return expected > topic.ShardCount() ? expected - topic.ShardCount() : 0;
    }

    // Hive gives a tablet new channels, but does not take them away.
    static bool NeedsChannels(const TChannelsBindings& have, const TChannelsBindings& want) {
        return have.size() < want.size()
            || (have.size() == want.size() && !Equal(have.begin(), have.end(), want.begin(), [](const auto& a, const auto& b) {
                return a.GetStoragePoolName() == b.GetStoragePoolName() && a.GetIOPS() == b.GetIOPS()
                    && a.GetThroughput() == b.GetThroughput() && a.GetSize() == b.GetSize();
            }));
    }

    static void UseShards(TApplyContext& c, TTopicInfo& topic, const TChannels& channels) {
        for (const auto& [shard, _] : topic.Shards) {
            if (NeedsChannels(c.SS.ShardInfos.at(shard).BindedChannels, channels.Partitions)) {
                c.Changes.UseShard(*c.TxState, shard, TTxState::CreateParts);
                c.Changes.EditShard(shard).BindedChannels = channels.Partitions;
            } else {
                c.Changes.UseSharedShard(*c.TxState, shard, TTxState::ConfigureParts); // its row does not change
            }
        }
        for (ui64 i = MissingShards(topic, *topic.AlterData); i > 0; --i) {
            const auto shard = c.Changes.CreateShard(*c.TxState,
                TShardInfo::PersQShardInfo(c.Id.GetTxId(), c.PathId()).WithBindedChannels(channels.Partitions));
            topic.Shards[shard] = new TTopicTabletInfo();
        }
        if (topic.HasBalancer()) {
            c.Changes.UseSharedShard(*c.TxState, topic.BalancerShardIdx, TTxState::ConfigureParts);
        } else {
            topic.BalancerShardIdx = c.Changes.CreateShard(*c.TxState,
                TShardInfo::PQBalancerShardInfo(c.Id.GetTxId(), c.PathId()).WithBindedChannels(channels.Balancer));
        }
    }

    // New partitions fill the tablets up to the average.
    static void AddPartitions(TTopicInfo& topic) {
        const auto& alter = *topic.AlterData;
        const size_t average = (topic.TotalPartitionCount + alter.PartitionsToAdd.size() + topic.Shards.size() - 1) / topic.Shards.size();
        auto tablet = topic.Shards.begin();
        for (const auto& added : alter.PartitionsToAdd) {
            while (tablet->second->Partitions.size() >= average) {
                ++tablet;
            }
            for (const ui32 id : added.ParentPartitionIds) {
                auto& parent = *topic.Partitions.at(id);
                parent.Status = NKikimrPQ::ETopicPartitionStatus::Inactive;
                parent.AlterVersion = alter.AlterVersion;
            }
            topic.AddPartition(tablet->first, NewPartition(added, alter.AlterVersion, alter.AlterVersion).Release());
        }
        topic.InitSplitMergeGraph();
    }
};

struct TDropTablet {
    using TReply = TEvPersQueue::TEvDropTabletReply;

    static bool Asks(TStepContext& c, const TShardIdx& shard) {
        const auto& info = c.SS.ShardInfos.at(shard);
        return info.TabletType == ETabletType::PersQueue && info.TabletID != InvalidTabletId;
    }

    static THolder<IEventBase> Request(TStepContext& c, const TShardIdx&) {
        auto event = MakeHolder<TEvPersQueue::TEvDropTablet>();
        event->Record.SetTxId(ui64(c.Id.GetTxId()));
        event->Record.SetRequestedState(NKikimrPQ::EDropped);
        return event;
    }

    static TTabletId From(const TReply& reply) {
        return TTabletId(reply.Record.GetTabletId());
    }

    static EReply OnReply(TStepContext&, const TShardIdx&, const TReply& reply) {
        return reply.Record.GetStatus() == NKikimrProto::OK && reply.Record.GetActualState() == NKikimrPQ::EDropped
            ? EReply::Done
            : EReply::Stop;
    }
};

struct TDropTopic {
    static constexpr TPartDesc Desc{
        .Name = "TDropPQ",
        .Type = TTxState::TxDropPQGroup,
        .Kind = EKind::Drop,
        .Target = NKikimrSchemeOp::EPathTypePersQueueGroup,
    };
    using TObject = TTopicInfo;
    using TSteps = TChain<
        NStep::TAsk<TTxState::DropParts, TDropTablet>,
        NStep::TDeleteShards,
        NStep::TPlan<>,
        NStep::TDone>;

    static void TargetRule(const TCheckContext&, const TPath::TChecker& checks) {
        checks
            .NotEmpty()
            .NotUnderDomainUpgrade()
            .IsAtLocalSchemeShard()
            .IsResolved()
            .NotDeleted()
            .NotUnderDeleting()
            .NotUnderOperation()
            .IsPQGroup();
    }

    // The topic of a changefeed goes only together with the changefeed.
    static void ParentRule(const TCheckContext& c, const TPath::TChecker& checks) {
        checks
            .NotEmpty()
            .IsResolved()
            .NotDeleted();
        if (checks && c.Parent->IsCdcStream()) {
            checks
                .IsCdcStream()
                .IsInsideCdcStreamPath()
                .IsUnderDeleting(NKikimrScheme::StatusNameConflict)
                .IsUnderTheSameOperation(c.Id.GetTxId());
        } else if (checks) {
            checks
                .IsLikeDirectory()
                .IsCommonSensePath()
                .NotUnderDeleting();
        }
    }

    static TChecked<> Check(const TCheckContext& c) {
        const auto& drop = c.Tx.GetDrop();
        if (drop.HasWaitPolicy() && drop.GetWaitPolicy() != NKikimrSchemeOp::EDropFailOnChanges) {
            return Invalid("drop policy isn't supported");
        }
        if (c.SS.Topics.at(c.Target->PathId)->AlterData) {
            return TRefusal{NKikimrScheme::StatusMultipleModifications, "Drop over Create/Alter"};
        }
        return TNothing{};
    }

    static void Apply(TApplyContext& c, TNothing&) {
        const auto& topic = *c.SS.Topics.at(c.PathId());
        for (const auto& [shard, _] : topic.Shards) {
            c.Changes.UseSharedShard(*c.TxState, shard, TTxState::DropParts); // its row does not change
        }
        if (topic.HasBalancer()) {
            c.Changes.UseSharedShard(*c.TxState, topic.BalancerShardIdx, TTxState::DeleteParts);
        }
    }

    static void OnPlan(TStepContext& c) {
        for (const auto& shard : c.TxState.Shards) { // KIKIMR-13173
            if (c.SS.ShardInfos.contains(shard.Idx)) {
                c.Operation.OnComplete.DeleteShard(shard.Idx);
            }
        }

        const auto& topic = *c.SS.Topics.at(c.PathId());
        ChangeUsage(c.Changes, c.PathId(),
            {1, topic.TotalPartitionCount, PQGroupReserve(topic.GetTabletConfig(), topic.ActivePartitionCount)}, {});

        const auto domainId = c.SS.ResolvePathIdForDomain(c.PathId());
        auto& domain = *c.SS.SubDomains.at(domainId);
        domain.AggrDiskSpaceUsage({}, topic.Stats);
        if (domain.CheckDiskSpaceQuotas(&c.SS)) {
            c.Changes.Rows([domainId](TSchemeShard& ss, NIceDb::TNiceDb& db) {
                ss.PersistSubDomainState(db, domainId, *ss.SubDomains.at(domainId));
            });
            c.Changes.Publish(domainId);
        }
        c.SS.ChangeDiskSpaceTopicsTotalBytes(domain.GetPQAccountStorage());
    }
};

} // namespace

DECL_REQUEST_NAME(ESchemeOpCreatePersQueueGroup, CreatePersQueueGroup)
DECL_PART_FACTORY(CreateNewPQ, TCreateTopic)
DECL_PART_FACTORY(CreateAlterPQ, TAlterTopic)
DECL_PART_FACTORY(CreateDropPQ, TDropTopic)

} // namespace NKikimr::NSchemeShard
