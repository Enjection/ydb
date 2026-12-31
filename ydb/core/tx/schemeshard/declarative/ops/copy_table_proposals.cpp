#include <ydb/core/tx/schemeshard/schemeshard__operation_copy_table.h>
#include <ydb/core/tx/schemeshard/schemeshard_impl.h>

#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream_impl_lite.h>

// CopyTable ConfigureParts proposal building on plain-data TShardProposalInputs
// (see schemeshard__operation_copy_table.h), so it runs without a live SchemeShard tablet.
namespace NKikimr::NSchemeShard::NCopyTable {

// Tablet-free wrapper over the shared fill pipeline
// (schemeshard_table_description.h): computes the partition range and applies
// the schema version.
void FillTableDescription(
    TTableInfo& tableInfo, ui32 partitionIdx, ui64 schemaVersion,
    const TString& path, const TString& name, TPathId pathId,
    NKikimrSchemeOp::TTableDescription* tableDescr,
    const NKikimrSchemeOp::TTableDescription* descriptionPatch,
    const NKikimrSchemeOp::TTableDescription* childrenTemplate
) {
    TString rangeBegin = (partitionIdx != 0)
        ? tableInfo.GetPartitions()[partitionIdx-1]->EndOfRange
        : TString();
    TString rangeEnd = tableInfo.GetPartitions()[partitionIdx]->EndOfRange;

    // For uniform partitioning we include range start and exclude range end
    FillTableDescriptionForShardIdx(
        {
            .TableInfo = tableInfo,
            .ShardIdx = tableInfo.GetPartitions()[partitionIdx]->ShardIdx,
            .RangeBegin = std::move(rangeBegin),
            .RangeEnd = std::move(rangeEnd),
            .RangeBeginInclusive = true,
            .RangeEndInclusive = false,
            .DescriptionPatch = descriptionPatch,
            .ChildrenTemplate = childrenTemplate,
            .Path = path,
            .Name = name,
            .PathId = pathId,
        },
        tableDescr
    );
    tableDescr->SetTableSchemaVersion(schemaVersion);
}

// The event envelope: all Record fields except TxBody, filled by the
// body-less TEvProposeTransaction constructor (datashard.h) and serialized
// once per pass; every staged message references it by refcount.
static TString BuildEnvelopeRecord(
    ui64 selfTabletId,
    const TActorId& selfId,
    TTxId txId,
    const NKikimrSubDomains::TProcessingParams& processingParams,
    ui64 subDomainPathId
) {
    auto ev = MakeHolder<TEvDataShard::TEvProposeTransaction>(
        NKikimrTxDataShard::TX_KIND_SCHEME, selfTabletId, selfId,
        ui64(txId), processingParams
    );
    if (subDomainPathId) {
        ev->Record.SetSubDomainPathId(subDomainPathId);
    }
    return ev->Record.SerializeAsString();
}

TRcBuf MakeTxBodyOpener(ui64 bodySize) {
    TString buf;
    {
        google::protobuf::io::StringOutputStream stream(&buf);
        google::protobuf::io::CodedOutputStream coded(&stream);
        coded.WriteTag((NKikimrTxDataShard::TEvProposeTransaction::kTxBodyFieldNumber << 3) | 0x02);
        coded.WriteVarint64(bodySize);
    }
    return MakePipeMessageFragment(std::move(buf));
}

namespace {

// A "piece" is a serialized TFlatSchemeTransaction; concatenating pieces of the
// common part and the per-partition delta inside the TxBody region merges them
// on parse (repeated fields concatenate, scalars last-win, message fields
// merge). The delta must contain no repeated fields present in the common
// part, and PartitionConfig must live in the delta only (a duplicated message
// field merges instead of overriding).
void SerializePiece(TString& out, NKikimrTxDataShard::TFlatSchemeTransaction& t) {
    out.clear();
    Y_PROTOBUF_SUPPRESS_NODISCARD t.SerializeToString(&out);
}

// Shared body of the dst proposal: the CreateTable description minus the
// per-partition fields (supplied by the delta), the ReceiveSnapshot table id
// (the ReceiveFrom list is per-partition) and the SeqNo.
TString BuildDstBodyCommon(const TShardProposalInputs& in) {
    NKikimrTxDataShard::TFlatSchemeTransaction t;
    auto* createTable = t.MutableCreateTable();
    // Partition 0's full description minus the delta fields; PartitionConfig is
    // emitted by the delta only (a duplicated message field merges on parse).
    // The dst-specific enrichments (HNSW identity, children) are applied by the
    // shared pipeline from the inputs.
    FillTableDescription(
        in.DstTable, 0, in.DstSchemaVersion, in.DstPath, in.DstName, in.TargetPathId, createTable,
        &in.DstDescriptionPatch, &in.DstChildrenTemplate
    );
    createTable->ClearPartitionConfig();
    createTable->ClearPartitionRangeBegin();
    createTable->ClearPartitionRangeEnd();
    createTable->ClearPartitionRangeBeginIsInclusive();
    createTable->ClearPartitionRangeEndIsInclusive();
    createTable->ClearTableSchemaVersion();

    // The impl table of an async index must learn its role at creation
    // (IsAsyncIndexImplTable): its datashards apply the collected index calls.
    if (in.DstIsAsyncIndexImpl) {
        t.MutableAsyncIndexInfo();
    }

    auto* snapshot = t.MutableReceiveSnapshot();
    snapshot->SetTableId_Deprecated(in.TargetPathId.LocalPathId);
    snapshot->MutableTableId()->SetOwnerId(in.TargetPathId.OwnerId);
    snapshot->MutableTableId()->SetTableId(in.TargetPathId.LocalPathId);

    TSchemeShard::FillSeqNo(t, in.SeqNo);

    TString piece;
    SerializePiece(piece, t);
    return piece;
}

// Shared body of the src proposal: SendSnapshot + ReadOnly for a plain copy, or
// CreateIncrementalBackupSrc with the drop/create notices for an incremental
// backup (the SendTo shard is per-partition), plus the SeqNo.
TString BuildSrcBodyCommon(const TShardProposalInputs& in) {
    NKikimrTxDataShard::TFlatSchemeTransaction t;
    if (in.UseIncrementalBackup) {
        auto& combined = *t.MutableCreateIncrementalBackupSrc();
        auto& snapshot = *combined.MutableSendSnapshot();
        snapshot.SetTableId_Deprecated(in.SourcePathId.LocalPathId);
        snapshot.MutableTableId()->SetOwnerId(in.SourcePathId.OwnerId);
        snapshot.MutableTableId()->SetTableId(in.SourcePathId.LocalPathId);

        const bool hasDrop = !in.StreamsToDrop.empty();
        const bool hasCreate = (in.CdcPathId != InvalidPathId);

        if (hasDrop) {
            auto& dropNotice = *combined.MutableDropCdcStreamNotice();
            in.SourcePathId.ToProto(dropNotice.MutablePathId());
            dropNotice.SetTableSchemaVersion(in.CoordVersion);

            for (const auto& id : in.StreamsToDrop) {
                id.ToProto(dropNotice.AddStreamPathId());
            }
        }

        if (hasCreate) {
            *combined.MutableCreateCdcStreamNotice() = in.CreateCdcNotice;
            combined.MutableCreateCdcStreamNotice()->SetTableSchemaVersion(in.CoordVersion);
        }
    } else {
        auto& snapshot = *t.MutableSendSnapshot();
        snapshot.SetTableId_Deprecated(in.SourcePathId.LocalPathId);
        snapshot.MutableTableId()->SetOwnerId(in.SourcePathId.OwnerId);
        snapshot.MutableTableId()->SetTableId(in.SourcePathId.LocalPathId);
        t.SetReadOnly(true);
    }

    TSchemeShard::FillSeqNo(t, in.SeqNo);

    TString piece;
    SerializePiece(piece, t);
    return piece;
}

// Per-partition dst CreateTable delta: the shard's range, schema version and
// the full (possibly per-shard-patched) PartitionConfig.
void BuildCreateTableDelta(const TShardProposalInputs& in, ui32 partitionIdx, NKikimrTxDataShard::TFlatSchemeTransaction& t) {
    auto* delta = t.MutableCreateTable();

    TString rangeBegin = (partitionIdx != 0)
        ? in.DstTable.GetPartitions()[partitionIdx-1]->EndOfRange
        : SerializeNullKey(in.DstTable.KeyColumnIds.size());
    delta->SetPartitionRangeBegin(std::move(rangeBegin));
    delta->SetPartitionRangeEnd(in.DstTable.GetPartitions()[partitionIdx]->EndOfRange);
    delta->SetPartitionRangeBeginIsInclusive(true);
    delta->SetPartitionRangeEndIsInclusive(false);
    delta->SetTableSchemaVersion(in.DstSchemaVersion);

    // Per-shard partition config for new-style shards. Emitted in the delta
    // only: a duplicated message field would merge on parse.
    if (const auto* patch = in.DstTable.PerShardPartitionConfig.FindPtr(in.DstTable.GetPartitions()[partitionIdx]->ShardIdx);
        patch || in.DstTable.TableDescription.HasPartitionConfig())
    {
        // The delta carries the cache config: project the tier model into
        // datashard-visible column families exactly like the member
        // FillTableDescriptionForShardIdx does for the shipped description.
        FillPartitionConfigFromCache(
            delta->MutablePartitionConfig(),
            in.DstTable,
            in.DstTable.GetPartitions()[partitionIdx]->ShardIdx
        );
    }
}

}

TVector<TShardProposal> BuildConfigurePartsProposals(const TShardProposalInputs& in) {
    const auto& srcPartitions = in.SrcTable.GetPartitions();
    const auto& dstPartitions = in.DstTable.GetPartitions();

    TVector<TShardProposal> proposals;
    if (dstPartitions.empty()) {
        return proposals;
    }
    proposals.reserve(dstPartitions.size() * 2);

    // Shared per-pass fragments: the event envelope (Record fields sans TxBody)
    // and the body common part. Every staged message references them by
    // refcount (see the lifecycle comment in schemeshard__pipe_messages.h).
    //NOTE: SubDomainPathId is set on dst proposals only - inherited behavior of the
    // pre-fragments code; src proposals never carry it.
    const TRcBuf dstEnvelope = MakePipeMessageFragment(BuildEnvelopeRecord(
        in.SelfTabletId, in.SelfId, in.TxId, in.DstProcessingParams, in.DstSubDomainPathId
    ));
    const TRcBuf srcEnvelope = MakePipeMessageFragment(BuildEnvelopeRecord(
        in.SelfTabletId, in.SelfId, in.TxId, in.DstProcessingParams, 0
    ));
    const TRcBuf dstBodyCommon = MakePipeMessageFragment(BuildDstBodyCommon(in));
    const TRcBuf srcBodyCommon = MakePipeMessageFragment(BuildSrcBodyCommon(in));

    // Scratch message on a per-call arena: Clear() between partitions keeps the
    // allocated string storage instead of freeing and reallocating it.
    google::protobuf::Arena arena;
    auto* scratchTx = google::protobuf::Arena::CreateMessage<NKikimrTxDataShard::TFlatSchemeTransaction>(&arena);
    TString scratch;

    for (ui32 i = 0; i < dstPartitions.size(); ++i) {
        const TShardIdx srcShardIdx = srcPartitions[i]->ShardIdx;
        const TTabletId srcDatashardId = in.ShardToTablet(srcShardIdx);
        const TShardIdx dstShardIdx = dstPartitions[i]->ShardIdx;
        const TTabletId dstDatashardId = in.ShardToTablet(dstShardIdx);

        // Dst "CreateTable + ReceiveParts" proposal: envelope | TxBody opener |
        // common body | delta (CreateTable delta + ReceiveFrom).
        {
            scratchTx->Clear();
            BuildCreateTableDelta(in, i, *scratchTx);
            scratchTx->MutableReceiveSnapshot()->AddReceiveFrom()->SetShard(ui64(srcDatashardId));
            SerializePiece(scratch, *scratchTx);

            TPipeMessageFragments fragments;
            fragments.Items.reserve(4);
            fragments.Items.push_back(dstEnvelope);
            fragments.Items.push_back(MakeTxBodyOpener(dstBodyCommon.GetSize() + scratch.size()));
            fragments.Items.push_back(dstBodyCommon);
            fragments.Items.push_back(MakePipeMessageFragment(std::move(scratch)));
            proposals.push_back({dstDatashardId, dstShardIdx, std::move(fragments)});
        }

        // Src "SendParts" / incremental-backup proposal: envelope | TxBody
        // opener | common body | delta (SendTo).
        {
            scratchTx->Clear();
            if (in.UseIncrementalBackup) {
                scratchTx->MutableCreateIncrementalBackupSrc()->MutableSendSnapshot()->AddSendTo()->SetShard(ui64(dstDatashardId));
            } else {
                scratchTx->MutableSendSnapshot()->AddSendTo()->SetShard(ui64(dstDatashardId));
            }
            SerializePiece(scratch, *scratchTx);

            TPipeMessageFragments fragments;
            fragments.Items.reserve(4);
            fragments.Items.push_back(srcEnvelope);
            fragments.Items.push_back(MakeTxBodyOpener(srcBodyCommon.GetSize() + scratch.size()));
            fragments.Items.push_back(srcBodyCommon);
            fragments.Items.push_back(MakePipeMessageFragment(std::move(scratch)));
            proposals.push_back({srcDatashardId, srcShardIdx, std::move(fragments)});
        }
    }

    return proposals;
}

}
