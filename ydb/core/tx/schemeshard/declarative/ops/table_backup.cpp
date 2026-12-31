#include "table_data.h"

#include <ydb/core/tx/schemeshard/schemeshard_export_flow_proposals.h>

#include <ydb/core/backup/common/omit_backup.h>
#include <ydb/library/table_digest/aggregate.h>

namespace NKikimr::NSchemeShard {

namespace {

using namespace NTableData;

TVirtualTimestamp CreatedAt(const TPathElement& path) {
    return {path.StepCreated, path.CreateTxId};
}

// A feed covers the exported data only if it was there before the copy that the export has made.
void AddCoveringFeed(google::protobuf::RepeatedPtrField<NKikimrSchemeOp::TAsyncReplicationFeed>& out,
    const NKikimrSchemeOp::TCdcStreamDescription& stream, const TVirtualTimestamp& snapshot, const TSchemeShard& ss)
{
    const bool forReplication = AnyOf(stream.GetUserAttributes(), [](const auto& attr) {
        return attr.GetKey() == NBackup::ASYNC_REPLICATION_ATTRIBUTE;
    });
    if (!forReplication || stream.GetState() == NKikimrSchemeOp::ECdcStreamStateDisabled) {
        return;
    }
    const auto* path = ss.PathsById.FindPtr(TPathId::FromProto(stream.GetPathId()));
    if (!path) {
        return;
    }
    const auto created = CreatedAt(**path);
    if (created.Empty() || snapshot < created) {
        return;
    }
    auto& feed = *out.Add();
    feed.SetName(stream.GetName());
    feed.SetCreateStep(created.Step);
    feed.SetCreateTxId(created.TxId);
}

// The tables of the indexes are copied together with the table. Async indexes are not exported.
void AddIndexFeeds(NKikimrSchemeOp::TBackupTask& task, const TVirtualTimestamp& snapshot, TSchemeShard& ss) {
    const auto& self = task.GetTable().GetSelf();
    const auto* source = ss.PathsById.FindPtr(TPathId(self.GetSchemeshardId(), self.GetPathId()));
    if (!source) {
        return;
    }
    for (const auto& [indexName, indexId] : (*source)->GetChildren()) {
        const auto* index = ss.PathsById.FindPtr(indexId);
        const auto* info = ss.Indexes.FindPtr(indexId);
        if (!index || (*index)->Dropped() || !info || (*info)->Type == NKikimrSchemeOp::EIndexTypeGlobalAsync) {
            continue;
        }
        for (const auto& [implName, implId] : (*index)->GetChildren()) {
            const auto* impl = ss.PathsById.FindPtr(implId);
            if (!impl || (*impl)->Dropped()) {
                continue;
            }
            auto& entry = *task.AddIndexAsyncReplicationFeeds();
            entry.SetImplTablePrefix(indexName + "/" + implName);
            for (const auto& [name, streamId] : (*impl)->GetChildren()) {
                const auto* path = ss.PathsById.FindPtr(streamId);
                const auto* stream = ss.CdcStreams.FindPtr(streamId);
                if (path && !(*path)->Dropped() && stream) {
                    NKikimrSchemeOp::TCdcStreamDescription description;
                    ss.DescribeCdcStream(streamId, name, *stream, description);
                    AddCoveringFeed(*entry.MutableFeeds(), description, snapshot, ss);
                }
            }
        }
    }
}

// Not stored with the task, so it is found again each time when the task is sent.
void AddFeeds(NKikimrSchemeOp::TBackupTask& task, const TPathElement& path, TSchemeShard& ss) {
    task.ClearAsyncReplicationFeeds();
    task.ClearAsyncReplicationFeedsKnown();
    task.ClearIndexAsyncReplicationFeeds();

    const auto snapshot = CreatedAt(path);
    if (!ss.Tables.at(path.PathId)->IsBackup || !snapshot) {
        return;
    }
    task.SetAsyncReplicationFeedsKnown(true);
    for (const auto& stream : task.GetTable().GetTable().GetCdcStreams()) {
        AddCoveringFeed(*task.MutableAsyncReplicationFeeds(), stream, snapshot, ss);
    }
    AddIndexFeeds(task, snapshot, ss);
}

// The item of an export that has asked for this backup.
struct TItem {
    TExportInfo::TPtr Export;
    ui32 Idx = 0;

    explicit operator bool() const { return bool(Export); }
    TExportInfo::TItem& Get() const { return Export->Items.at(Idx); }

    bool HasKindOf(const NKikimrSchemeOp::TBackupTask& task) const {
        return (Export->Kind == TExportInfo::EKind::S3 && task.HasS3Settings())
            || (Export->Kind == TExportInfo::EKind::FS && task.HasFSSettings());
    }
};

TItem FindItem(TSchemeShard& ss, TTxId id) {
    const auto* route = ss.TxIdToExport.FindPtr(id);
    if (!route) {
        return {};
    }
    const auto info = ss.Exports.Value(route->first, nullptr);
    if (!info || !IsIn({TExportInfo::EKind::S3, TExportInfo::EKind::FS}, info->Kind) || route->second >= info->Items.size()) {
        return {};
    }
    return {info, route->second};
}

// The item, if the export still runs and wants a checksum of the table.
TItem FindChecksumItem(TSchemeShard& ss, TTxId id, const TTxState& tx) {
    const auto item = FindItem(ss, id);
    const bool active = item && !tx.Cancel
        && item.Export->ShouldComputeTableChecksum(item.Idx)
        && item.Get().WaitTxId == id
        && item.Export->IsWorking()
        && !item.Get().Issue;
    return active ? item : TItem();
}

TStringBuf Algorithm() {
    return NYql::NDigest::GetAlgorithmName(NYql::NDigest::EAlgorithm::CityHash64);
}

// Takes the secrets of the export into the task. False if the backup must not run any more.
bool AddExportSettings(NKikimrSchemeOp::TBackupTask& task, TTxId id, TOperationContext& context) {
    const auto item = FindItem(*context.SS, id);
    if (!item || item.Get().WaitTxId != id || !item.HasKindOf(task)) {
        return true;
    }
    if (!item.Export->IsWorking() || item.Get().Issue) {
        return false;
    }
    const bool checksum = item.Export->ShouldComputeTableChecksum(item.Idx);
    if (const auto error = RestoreExportBackupEncoding(*item.Export, item.Idx, task)) {
        item.Get().Issue = TStringBuilder()
            << (checksum ? "Cannot prepare table checksum backup: " : "Cannot prepare backup encoding: ") << error;
        NIceDb::TNiceDb db(context.GetDB());
        context.SS->PersistExportItemState(db, *item.Export, item.Idx);
        return false;
    }
    if (checksum) {
        task.SetComputeTableChecksum(true);
    }
    return true;
}

struct TBackup {
    static constexpr const char* Name = "TBackup";
    static constexpr auto Type = TTxState::TxBackup;
    static constexpr auto PathState = NKikimrSchemeOp::EPathStateBackup;
    using TCancel = TEvDataShard::TEvCancelBackup;

    static bool HasTask(const TTxTransaction& tx) {
        return tx.HasBackup();
    }

    static const NKikimrSchemeOp::TBackupTask& Task(const TTxTransaction& tx) {
        return tx.GetBackup();
    }

    static std::optional<TRefusal> CheckChecksum(const TCheckContext& c) {
        const auto& task = Task(c.Tx);
        if (!task.GetComputeTableChecksum()) {
            return std::nullopt;
        }
        if (!c.Tx.GetInternal() || !c.Target->IsTable() || (!task.HasS3Settings() && !task.HasFSSettings())) {
            return TRefusal{NKikimrScheme::StatusInvalidParameter,
                "Table checksum requires an internal row-table export to S3 or filesystem"};
        }
        const auto* route = c.SS.TxIdToExport.FindPtr(c.Id.GetTxId());
        const auto info = route ? c.SS.Exports.Value(route->first, nullptr) : nullptr;
        if (info && info->IsWorking() && info->ShouldComputeTableChecksum(route->second)) {
            return std::nullopt;
        }
        if (route && (!info || !info->IsCancelling())) {
            // The only write of a refused request: the export can be forgotten before it gets this answer.
            c.Raw()->TxIdToExport.erase(c.Id.GetTxId());
        }
        return TRefusal{NKikimrScheme::StatusPreconditionFailed, "Export is no longer transferring"};
    }

    static std::optional<TRefusal> Check(const TCheckContext& c) {
        if (auto refusal = CheckChecksum(c)) {
            return refusal;
        }
        if (const auto* table = c.SS.Tables.FindPtr(c.Target->PathId)) {
            for (const auto& [_, column] : (*table)->Columns) {
                if (column.DefaultKind == ETableColumnDefaultKind::FromExpression && !column.IsDropped()) {
                    return TRefusal{NKikimrScheme::StatusPreconditionFailed, TStringBuilder()
                        << "Cannot backup table with " << (column.IsGenerated() ? "generated" : "DEFAULT expression")
                        << " column '" << column.Name << "'"};
                }
            }
        }
        return std::nullopt;
    }

    static void SaveTask(TApplyContext& c) {
        const auto pathId = c.PathId();
        const auto& task = Task(c.Tx);
        WithTable(c.SS, pathId, [&](auto& table) {
            c.Changes.OnUndo([pathId, before = table.BackupSettings](TSchemeShard& ss) {
                WithTable(ss, pathId, [&](auto& table) { table.BackupSettings = before; });
            });
            table.BackupSettings = task;
        });
        c.Changes.Rows([pathId](TSchemeShard& ss, NIceDb::TNiceDb& db) {
            WithTable(ss, pathId, [&](auto& table) { ss.PersistBackupSettings(db, pathId, table.BackupSettings); });
        });

        const bool needsExport = task.GetComputeTableChecksum() || task.HasCompression() || task.HasEncryptionSettings();
        if (!c.Tx.GetInternal() || !needsExport || (c.Target->IsColumnTable() && !task.HasS3Settings())) {
            return;
        }
        // Stored together with the task: a restart can come before the export gets the answer to its request.
        const auto item = FindItem(c.SS, c.Id.GetTxId());
        if (item && item.HasKindOf(task) && item.Get().WaitTxId == InvalidTxId) {
            c.Changes.OnUndo([item](TSchemeShard&) { item.Get().WaitTxId = InvalidTxId; });
            item.Get().WaitTxId = c.Id.GetTxId();
            c.Changes.Rows([item](TSchemeShard& ss, NIceDb::TNiceDb& db) { ss.PersistExportItemState(db, *item.Export, item.Idx); });
        }
    }

    static void RemoveTask(TSchemeShard& ss, NIceDb::TNiceDb& db, const TPathId& pathId) {
        ss.PersistBackupDone(db, pathId);
    }

    static void SendTasks(TOperationId id, TTxState& tx, TOperationContext& context) {
        auto& ss = *context.SS;
        const auto pathId = tx.TargetPathId;
        const auto path = TPath::Init(pathId, context.SS);
        const bool rowTable = path->IsTable();

        auto task = WithTable(ss, pathId, [](auto& table) { return table.BackupSettings; });
        if (rowTable) {
            task.ClearComputeTableChecksum();
        }
        if (!tx.Cancel && (rowTable || task.HasS3Settings()) && !AddExportSettings(task, id.GetTxId(), context)) {
            if (rowTable) {
                tx.Cancel = true;
                NIceDb::TNiceDb db(context.GetDB());
                ss.PersistCancelTx(db, id, tx);
            } else {
                task.Clear(); // the ColumnShard reports a failure
            }
        }
        const auto snapshot = CreatedAt(*path.Base());
        task.SetSourceDatabase(path.GetDomainPathString());
        task.SetSnapshotStep(snapshot.Step);
        task.SetSnapshotTxId(snapshot.TxId);
        if (rowTable) {
            if (tx.Cancel) {
                task.Clear(); // the shards take part in the transaction, but upload nothing
            } else {
                AddFeeds(task, *path.Base(), ss);
            }
        }

        const auto seqNo = ss.StartRound(tx);
        for (ui32 i = 0; i < tx.Shards.size(); ++i) {
            const auto idx = tx.Shards[i].Idx;
            const auto tabletId = ss.ShardInfos.at(idx).TabletID;
            if (rowTable) {
                context.OnComplete.BindMsgToPipe(id, tabletId, idx,
                    ss.MakeDataShardProposal(pathId, id, ss.FillBackupTxBody(pathId, task, i, seqNo), context.Ctx).Release());
                task.ClearIndexExportPrefixes();
            } else {
                NKikimrTxColumnShard::TBackupTxBody body;
                *body.MutableBackupTask() = task;
                body.MutableBackupTask()->SetTableId(pathId.LocalPathId);
                body.MutableBackupTask()->SetShardNum(i);
                context.OnComplete.BindMsgToPipe(id, tabletId, idx,
                    ss.MakeColumnShardProposal(pathId, id, seqNo, body.SerializeAsString(), context.Ctx, NKikimrTxColumnShard::TX_KIND_BACKUP).Release());
            }
            // Only the first shard writes the scheme.
            task.ClearTable();
            task.ClearChangefeedUnderlyingTopics();
        }
    }

    static TMaybe<TStringBuf> DigestAlgorithm(TOperationId id, const TTxState& tx, TSchemeShard& ss) {
        return FindChecksumItem(ss, id.GetTxId(), tx) ? MakeMaybe(Algorithm()) : Nothing();
    }

    static ui64 RequestUnits(ui64 bytes, ui64) {
        return TRUCalculator::ReadTable(bytes);
    }

    static bool NeedToBill(TSchemeShard& ss, const TPathId& pathId) {
        return WithTable(ss, pathId, [](auto& table) { return table.BackupSettings.GetNeedToBill(); });
    }

    static void Finish(TOperationId id, TTxState& tx, TOperationContext& context) {
        NIceDb::TNiceDb db(context.GetDB());
        auto& result = WithTable(*context.SS, tx.TargetPathId, [&](auto& table) -> auto& {
            return AddResult(table, table.BackupHistory, id.GetTxId(), tx);
        });
        const auto item = FindChecksumItem(*context.SS, id.GetTxId(), tx);
        if (item && result.SuccessShardCount == result.TotalShardCount && context.SS->Tables.contains(tx.TargetPathId)) {
            try {
                result.TableDigest = result.GetMergedTableDigest(Algorithm(), false).Serialize();
            } catch (const std::exception& e) {
                item.Get().Issue = TStringBuilder() << "cannot merge table checksum: " << e.what();
                context.SS->PersistExportItemState(db, *item.Export, item.Idx);
            }
        }
        context.SS->PersistCompletedBackup(db, id.GetTxId(), tx, result);
    }
};

} // namespace

DECL_PART_FACTORY(CreateBackup, NTableData::TTransfer<TBackup>)

} // namespace NKikimr::NSchemeShard
