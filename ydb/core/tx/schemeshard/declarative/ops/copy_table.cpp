#include "copy_move.h"

#include <ydb/core/tx/schemeshard/schemeshard__operation_copy_table.h>
#include <ydb/core/tx/schemeshard/schemeshard__tenant_shred_manager.h>
#include <ydb/core/tx/schemeshard/schemeshard_cdc_stream_common.h>

#include <util/generic/algorithm.h>

namespace NKikimr::NSchemeShard {

namespace {

using namespace NDecl;

constexpr TStringBuf CopyTableBarrier = "CopyTableBarrier";

struct TCopyData {
    TPath Source;
    TVector<TPathId> StreamsToDrop;
    TTableInfo::TPtr Table;
    TChannelsBindings Channels;
    TMaybe<NKikimrSchemeOp::TPartitionConfig> ShardConfig;
};

// Streams of the source that this operation drops. An incremental backup replaces its stream.
TVector<TPathId> DroppedStreams(const TStepContext& c) {
    TVector<TPathId> result;
    for (const auto& [_, id] : SourceOf(c)->GetChildren()) {
        const auto child = c.SS.PathsById.at(id);
        if (child->IsCdcStream() && !child->Dropped() && child->DropTxId == c.Id.GetTxId()) {
            result.push_back(id);
        }
    }
    return result;
}

bool ChangesStreams(const TStepContext& c) {
    return c.TxState.CdcPathId || DroppedStreams(c);
}

// The copy has the schema of the source with the partition config of the request.
NKikimrSchemeOp::TTableDescription DescribeCopy(const TCheckContext& c, const TTableInfo& source) {
    const auto& request = c.Tx.GetCreateTable();

    NKikimrSchemeOp::TTableDescription schema;
    c.SS.DescribeTable(source, AppData()->TypeRegistry, true, &schema);
    schema.SetName(request.GetName());
    *schema.MutablePartitionConfig() = request.GetPartitionConfig();
    schema.SetSystemColumnNamesAllowed(true);
    schema.SetIsBackup(request.GetIsBackup());
    schema.ClearReplicationConfig();
    schema.ClearIncrementalBackupConfig();
    if (request.GetOmitFollowers()) {
        schema.MutablePartitionConfig()->AddFollowerGroups()->Clear();
    }

    const auto coolsDown = [](const auto& tier) { return tier.HasMoveToTier(); };
    const auto& ttl = source.TTLSettings();
    if (request.GetIsBackup()) {
        schema.ClearTTLSettings();
    } else if (request.GetPartitionConfig().HasTieringPolicy() && AnyOf(ttl.GetEnabled().GetTiers(), coolsDown)) {
        // The policy of the copy replaces the inherited tiers, only the deletion of rows stays.
        *schema.MutableTTLSettings() = ttl;
        auto& settings = *schema.MutableTTLSettings()->MutableEnabled();
        settings.ClearTiers();
        for (const auto& tier : ttl.GetEnabled().GetTiers()) {
            if (!coolsDown(tier)) {
                *settings.AddTiers() = tier;
            }
        }
        if (!settings.TiersSize()) {
            schema.MutableTTLSettings()->MutableDisabled();
        }
    }
    return schema;
}

// The domain can get its coordinators right now.
bool SupportsTransactions(const TPath& path) {
    const auto domain = path.DomainInfo();
    return domain->IsSupportTransactions() || (domain->GetAlter() && domain->GetAlter()->IsSupportTransactions());
}

std::optional<TRefusal> BindChannels(const TCheckContext& c, TCopyData& copy) {
    const auto domainId = c.Parent.GetPathIdForDomain();
    TString error;
    if (c.SS.IsStorageConfigLogic(copy.Table)) {
        TVector<TStorageRoom> rooms;
        rooms.emplace_back(0);
        THashMap<ui32, ui32> familyRooms;
        if (!c.Raw()->GetBindingsRooms(domainId, copy.Table->PartitionConfig(), rooms, familyRooms, copy.Channels, error)) {
            return TRefusal{NKikimrScheme::StatusInvalidParameter,
                "database doesn't have required storage pools to create tablet with storage config, details: " + error};
        }
        copy.Table->SetRoom(rooms[0]);

        auto& config = copy.ShardConfig.ConstructInPlace();
        for (const auto& room : rooms) {
            config.AddStorageRooms()->CopyFrom(room);
        }
        for (const auto& [family, room] : familyRooms) {
            auto& entry = *config.AddColumnFamilies();
            entry.SetId(family);
            entry.SetRoom(room);
        }
    } else if (c.SS.IsCompatibleChannelProfileLogic(domainId, copy.Table)
        && !c.SS.GetChannelsBindings(domainId, copy.Table, copy.Channels, error))
    {
        return TRefusal{NKikimrScheme::StatusInvalidParameter, error};
    }
    return std::nullopt;
}

// Each shard of the copy receives the data of one shard of the source.
class TConfigureCopy : public NStep::TBase {
public:
    TConfigureCopy(TOperationId id, TTxState::ETxState next) : TBase("TConfigureCopy", id, next) {}

    using TBase::HandleReply;

    bool ProgressState(TOperationContext& context) override {
        TChanges changes(context, Id);
        TStepContext c(context, Id, changes);
        auto& tx = c.TxState;
        const auto source = c.SS.Tables.at(tx.SourcePathId);
        const auto streamsToDrop = DroppedStreams(c);
        const bool changesStreams = ChangesStreams(c);

        ui64 sourceVersion = 0;
        NKikimrTxDataShard::TCreateCdcStreamNotice createStream;
        if (changesStreams) {
            source->InitAlterData(Id);
            sourceVersion = source->AlterData->CoordinatedSchemaVersion.GetOrElse(source->AlterVersion + 1);
            changes.Rows([id = tx.SourcePathId, alter = source->AlterData](TSchemeShard& ss, NIceDb::TNiceDb& db) {
                ss.PersistAddAlterTable(db, id, alter);
            });
            if (tx.CdcPathId) {
                NCdcStreamAtTable::FillNotice(tx.CdcPathId, context, createStream);
            }
        }

        NKikimrSchemeOp::TTableDescription indexOwner;
        FillHnswPostingTableDescription(c.SS, c.PathId(), true, &indexOwner);
        NKikimrSchemeOp::TTableDescription children; // an async index needs them from the first write
        if (!AppData()->DisableRichTableDescriptionForTest) {
            c.SS.FillChildrenDescriptionTemplate(c.PathId(), c.Target.Base(), true, &children);
        }

        tx.ClearShardsInProgress();
        auto proposals = NCopyTable::BuildConfigurePartsProposals({
            .SrcTable = *source,
            .DstTable = *c.SS.Tables.at(c.PathId()),
            .ShardToTablet = [&](TShardIdx idx) { return c.SS.ShardInfos.at(idx).TabletID; },
            .SourcePathId = tx.SourcePathId,
            .TargetPathId = c.PathId(),
            .CdcPathId = tx.CdcPathId,
            .DstSubDomainPathId = c.SS.ResolvePathIdForDomain(c.PathId()).LocalPathId,
            .DstProcessingParams = c.SS.SelectProcessingParams(c.PathId()),
            .SelfTabletId = c.SS.TabletID(),
            .SelfId = c.Ctx.SelfID,
            .SeqNo = c.SS.StartRound(tx),
            .DstSchemaVersion = NEW_TABLE_ALTER_VERSION,
            .TxId = Id.GetTxId(),
            .DstPath = c.Target.PathString(),
            .DstName = c.Target->Name,
            .DstChildrenTemplate = children,
            .DstDescriptionPatch = indexOwner,
            .DstIsAsyncIndexImpl = c.SS.IsAsyncIndexImplTable(c.PathId()),
            .UseIncrementalBackup = changesStreams,
            .StreamsToDrop = streamsToDrop,
            .CoordVersion = sourceVersion,
            .CreateCdcNotice = createStream,
        });
        for (auto& one : proposals) {
            context.OnComplete.BindMsgToPipe(Id, one.TabletId, one.ShardIdx,
                TEvDataShard::TEvProposeTransaction::EventType, std::move(one.Fragments));
        }
        tx.UpdateShardsInProgress();
        changes.Commit();
        return false;
    }

    bool HandleReply(TEvDataShard::TEvProposeTransactionResult::TPtr& ev, TOperationContext& context) override {
        return NTableState::CollectProposeTransactionResults(Id, ev, context);
    }
};

struct TCopyTable {
    static constexpr TPartDesc Desc{
        .Name = "TCopyTable",
        .Type = TTxState::TxCopyTable,
        .Kind = EKind::Create,
        .Target = NKikimrSchemeOp::EPathTypeTable,
    };
    using TSteps = TChain<
        NStep::TCreateShards,
        NStep::TOwn<TTxState::ConfigureParts, TConfigureCopy>,
        NStep::TPlan<NStep::EPlan::WithShards>,
        NStep::TWaitShards,
        NStep::TBarrier<TTxState::CopyTableBarrier, CopyTableBarrier>,
        NStep::TDoneInTargetState>;

    static TString Name(const TTxTransaction& tx) {
        return tx.GetCreateTable().GetName();
    }

    static TPath Source(const TCheckContext& c) {
        return c.Resolve(c.Tx.GetCreateTable().GetCopyFromTable());
    }

    static bool ForIndex(const TCheckContext& c) {
        return c.Parent.IsResolved() && c.Parent->IsTableIndex();
    }

    static std::optional<TRefusal> CheckRequest(const TCheckContext& c) {
        const auto source = Source(c);
        const auto checks = source.Check();
        checks
            .NotEmpty()
            .IsResolved()
            .NotDeleted()
            .NotUnderDeleting()
            .IsTable();
        if (!c.Tx.GetCreateTable().GetAllowUnderSameOperation()) {
            checks
                .NotUnderTheSameOperation(c.Id.GetTxId())
                .NotUnderOperation();
        }
        if (checks) {
            if (ForIndex(c)) {
                checks.IsInsideTableIndexPath();
            } else if (!source.ShouldSkipCommonPathCheckForIndexImplTable()) {
                checks.IsCommonSensePath();
            }
        }
        if (checks && c.Tx.HasCreateCdcStream()) {
            NCdcStreamAtTable::CheckSrcDirOnPropose(checks, source);
        }
        return checks ? std::nullopt : std::make_optional(TRefusal::From(checks));
    }

    static void ParentRule(const TCheckContext& c, const TPath::TChecker& checks) {
        checks
            .NotEmpty()
            .NotUnderDomainUpgrade()
            .IsAtLocalSchemeShard()
            .IsResolved()
            .NotDeleted()
            .NotUnderDeleting()
            .FailOnRestrictedCreateInTempZone(c.Tx.GetAllowCreateInTempDir());
        if (!checks) {
            return;
        }
        if (ForIndex(c)) {
            checks
                .IsInsideTableIndexPath()
                .IsUnderCreating(NKikimrScheme::StatusNameConflict)
                .IsUnderTheSameOperation(c.Id.GetTxId());
        } else {
            checks
                .IsCommonSensePath()
                .IsLikeDirectory();
            if (!c.Tx.GetCreateTable().GetAllowUnderSameOperation()) {
                checks.NotUnderOperation();
            }
        }
        if (checks && c.Tx.HasCreateCdcStream()) {
            NCdcStreamAtTable::CheckWorkingDirOnPropose(checks, ForIndex(c));
        }
    }

    static void TargetRule(const TCheckContext& c, const TPath::TChecker& checks) {
        if (c.Target.IsResolved()) {
            checks
                .NotUnderDeleting()
                .FailOnExist(Desc.Target, !c.Tx.GetFailOnExist());
        } else {
            checks
                .NotEmpty()
                .NotResolved();
        }
        if (!checks) {
            return;
        }

        const auto source = Source(c);
        const bool isBackup = c.Tx.GetCreateTable().GetIsBackup();
        if (!ForIndex(c) && !isBackup) {
            checks.DepthLimit();
        }
        checks
            .IsValidLeafName(c.UserToken)
            .IsTheSameDomain(source)
            .IsValidACL(c.Tx.GetModifyACL().GetDiffACL());
        if (checks && !isBackup) {
            checks
                .PathsLimit()
                .DirChildrenLimit()
                .PathShardsLimit(source.Shards())
                .ShardsLimit(source.Shards());
        }
    }

    static TChecked<TCopyData> Check(const TCheckContext& c) {
        using enum NKikimrScheme::EStatus;
        const auto& request = c.Tx.GetCreateTable();
        TCopyData copy{.Source = Source(c)};
        const auto& sourceId = copy.Source->PathId;
        const auto source = c.SS.Tables.at(sourceId);

        if (!SupportsTransactions(c.Parent)) {
            return TRefusal{StatusNameConflict, "Inclusive subDomain do not support shared transactions"};
        }
        TString error;
        if (!request.GetIsBackup() && !c.SS.CheckLocks(sourceId, c.Tx, error)) {
            return TRefusal{StatusMultipleModifications, error};
        }
        if (PartitionConfigHasExternalBlobsEnabled(source->PartitionConfig())) {
            return TRefusal{StatusPreconditionFailed, "source table contains external blobs, copy operation is not safe so prohibited"};
        }
        if (source->PartitionConfig().GetShadowData()) {
            return TRefusal{StatusPreconditionFailed, "Cannot copy tables with enabled ShadowData"};
        }

        for (const auto& name : request.GetDropSrcCdcStream().GetStreamName()) {
            const auto stream = copy.Source.Child(name);
            const auto checks = stream.Check();
            checks.NotEmpty().IsResolved().NotDeleted().IsCdcStream();
            if (!checks) {
                return TRefusal::From(checks);
            }
            copy.StreamsToDrop.push_back(stream->PathId);
        }

        auto schema = DescribeCopy(c, *source);
        const bool isServerless = c.SS.IsServerlessDomain(c.Resolve(c.SS.RootPathId()));
        NKikimrSchemeOp::TPartitionConfig config;
        if (!TPartitionConfigMerger::ApplyChanges(config, source->PartitionConfig(), schema.GetPartitionConfig(), schema.GetColumns(),
                AppData(), isServerless, error)
            || !TPartitionConfigMerger::VerifyCreateParams(config, AppData(), AppData()->AllowShadowDataInSchemeShardForTests, error))
        {
            return TRefusal{StatusInvalidParameter, error};
        }
        *schema.MutablePartitionConfig() = config;

        const auto& flags = AppData()->FeatureFlags;
        const auto domain = c.Parent.DomainInfo();
        const auto created = TTableInfo::CreateAlterData(nullptr, schema, *AppData()->TypeRegistry, domain->GetSchemeLimits(), *domain, {
            .EnableTablePgTypes = true,
            .DisablePgCompatibility = flags.GetDisablePgCompatibility(),
            .EnableTableDatetime64 = true,
            .EnableParameterizedDecimal = true,
            .EnableDetailedMetrics = true,
            .EnableColumnStatistics = flags.GetEnableColumnStatistics(),
            .EnableGeneratedStored = flags.GetEnableGeneratedStored(),
            .EnableGeneratedVirtual = flags.GetEnableGeneratedVirtual(),
            .EnableDataTiering = flags.GetEnableDataTiering(),
            .EnableDefaultFromExpression = flags.GetEnableDefaultFromExpression(),
        }, error, LocalSequences(c.SS, copy.Source));
        if (!created) {
            return TRefusal{StatusSchemeError, error};
        }
        copy.Table = new TTableInfo(std::move(*created));
        copy.Table->PartitionsInShardIdxFormat = source->PartitionsInShardIdxFormat;

        if (auto refusal = BindChannels(c, copy)) {
            return *refusal;
        }
        return copy;
    }

    static void NewPath(const TCheckContext& c, const TCopyData& copy, TNewPath& path) {
        path.ACL.clear(); // checked, but a copy never took it
        path.UserAttrs = new TUserAttributes(1);
        path.UserAttrs->Attrs = copy.Source->UserAttrs->Attrs;
        path.IsBackup = c.Tx.GetCreateTable().GetIsBackup();
    }

    static TPathId SourcePath(const TCheckContext&, const TCopyData& copy) {
        return copy.Source->PathId;
    }

    // The source loses a stream, but a table has no version of its children.
    static bool CountsChildren(const TPathElement& parent, bool) {
        return !parent.IsTable();
    }

    static void Apply(TApplyContext& c, TCopyData& copy) {
        const auto& request = c.Tx.GetCreateTable();
        const auto& sourceId = copy.Source->PathId;
        c.Changes.PublishDropped();
        c.Changes.LockPath(sourceId, NKikimrSchemeOp::EPathStateCopying);
        for (const auto& stream : copy.StreamsToDrop) {
            c.Changes.LockPath(stream, NKikimrSchemeOp::EPathStateDrop);
        }
        if (c.Tx.HasCreateCdcStream()) {
            c.TxState->CdcPathId = sourceId;
        }
        if (request.HasPathState()) {
            c.TxState->TargetPathTargetState = request.GetPathState();
        }

        CreateShards(c, copy);
        c.Changes.Create(c.PathId(), copy.Table);
        AddFormatGauge(c.Changes, *copy.Table);
        WaitForSplits(c, sourceId);
    }

    static void CreateShards(TApplyContext& c, TCopyData& copy) {
        auto shard = TShardInfo::DataShardInfo(c.Id.GetTxId(), c.PathId());
        shard.BindedChannels = copy.Channels;

        TVector<TTableShardInfo> partitions;
        TVector<TShardIdx> created;
        for (const auto* source : c.SS.Tables.at(copy.Source->PathId)->GetPartitions()) {
            c.Changes.UseSharedShard(*c.TxState, source->ShardIdx, TTxState::ConfigureParts);
            const auto idx = c.Changes.CreateShard(*c.TxState, TShardInfo(shard), copy.Table->IsBackup);
            created.push_back(idx);

            auto& partition = partitions.emplace_back(*source);
            partition.ShardIdx = idx;
            partition.LastCondEraseLag.Clear();
            if (copy.ShardConfig) {
                copy.Table->PerShardPartitionConfig[idx] = *copy.ShardConfig;
            }
        }
        c.SS.SetPartitioning(c.PathId(), copy.Table, std::move(partitions));

        if (copy.ShardConfig) {
            c.Changes.Rows([created, config = *copy.ShardConfig](TSchemeShard& ss, NIceDb::TNiceDb& db) {
                for (const auto& idx : created) {
                    ss.PersistAddTableShardPartitionConfig(db, idx, config);
                }
            });
        }
        if (c.SS.EnableShred && c.SS.TenantShredManager->GetStatus() == EShredStatus::IN_PROGRESS) {
            c.OnComplete.Send(c.SS.SelfId(), new TEvPrivate::TEvAddNewShardToShred(std::move(created)));
        }
    }

    static void OnPlan(TStepContext& c) {
        c.Changes.PublishDropped();
        c.Changes.Edit<TTableInfo>(c.PathId()).AlterVersion = NEW_TABLE_ALTER_VERSION;
        c.Changes.Rows([id = c.PathId()](TSchemeShard& ss, NIceDb::TNiceDb& db) { ss.PersistTableCreated(db, id); });
        RaiseIndex(c, c.ParentPathId(), NEW_TABLE_ALTER_VERSION);
        StartTtl(c);

        const auto source = SourceOf(c);
        if (ChangesStreams(c)) {
            FinishStreams(c, source);
        }
        c.Changes.Publish(source->PathId);
    }

    static void FinishStreams(TStepContext& c, const TPath& source) {
        auto& table = c.Changes.Edit<TTableInfo>(source->PathId);
        table.AlterVersion = Max(table.AlterVersion, *table.AlterData->CoordinatedSchemaVersion);
        const bool lastUser = table.ReleaseAlterData(c.Id);
        c.Changes.Rows([id = source->PathId, lastUser](TSchemeShard& ss, NIceDb::TNiceDb& db) {
            ss.PersistTableAlterVersion(db, id, ss.Tables.at(id));
            if (lastUser) {
                ss.PersistClearAlterTableFull(db, id);
            }
        });
        RaiseIndex(c, source->ParentPathId, table.AlterVersion);
        RaiseChildIndexes(c, source, table.AlterVersion);

        for (const auto& stream : DroppedStreams(c)) {
            c.Changes.DropPath(stream, c.Step);
            c.Changes.Remove<TCdcStreamInfo>(stream);
        }
    }

    // The source can be outside of the dropped database.
    static void OnForceDrop(TStepContext& c) {
        c.Changes.EditPath(c.TxState.SourcePathId).PathState = NKikimrSchemeOp::EPathStateNoChanges;
    }
};

} // namespace

// The sequences and the final state are read from the source and the request.
ISubOperation::TPtr CreateCopyTable(TOperationId id, const TTxTransaction& tx, const THashSet<TString>&, TMaybe<TPathElement::EPathState>) {
    return MakeSubOperation<TDeclared<TCopyTable>>(id, tx);
}

ISubOperation::TPtr CreateCopyTable(TOperationId id, TTxState::ETxState state, TTxState*) {
    Y_ABORT_UNLESS(state != TTxState::Invalid);
    return MakeSubOperation<TDeclared<TCopyTable>>(id, state);
}

} // namespace NKikimr::NSchemeShard
