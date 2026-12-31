#include "table_data.h"

namespace NKikimr::NSchemeShard {

namespace {

using namespace NTableData;

// The item of an import with a checksum to compare. The number is its place in the import.
std::pair<TImportInfo::TPtr, ui32> FindChecksumItem(TSchemeShard& ss, TTxId id, const TPathId& pathId) {
    const auto* route = ss.TxIdToImport.FindPtr(id);
    if (!route) {
        return {};
    }
    const auto [importId, idx] = *route;
    const auto info = ss.Imports.Value(importId, nullptr);
    if (!info || !info->ShouldValidateTableChecksum()) {
        return {};
    }
    const auto& item = info->Items.at(idx);
    if (item.DstPathId != pathId || !item.Metadata.GetTableChecksum()) {
        return {};
    }
    return {info, idx};
}

struct TRestore {
    static constexpr const char* Name = "TRestore";
    static constexpr auto Type = TTxState::TxRestore;
    static constexpr auto PathState = NKikimrSchemeOp::EPathStateRestore;
    using TCancel = TEvDataShard::TEvCancelRestore;

    static bool HasTask(const TTxTransaction& tx) {
        return tx.HasRestore();
    }

    static const NKikimrSchemeOp::TRestoreTask& Task(const TTxTransaction& tx) {
        return tx.GetRestore();
    }

    static std::optional<TRefusal> Check(const TCheckContext&) {
        return std::nullopt;
    }

    static void SaveTask(TApplyContext& c) {
        const auto pathId = c.PathId();
        WithTable(c.SS, pathId, [&](auto& table) {
            c.Changes.OnUndo([pathId, before = table.RestoreSettings](TSchemeShard& ss) {
                WithTable(ss, pathId, [&](auto& table) { table.RestoreSettings = before; });
            });
            table.RestoreSettings = Task(c.Tx);
        });
        c.Changes.Rows([pathId, task = Task(c.Tx).SerializeAsString()](TSchemeShard&, NIceDb::TNiceDb& db) {
            db.Table<Schema::RestoreTasks>().Key(pathId.OwnerId, pathId.LocalPathId).Update(
                NIceDb::TUpdate<Schema::RestoreTasks::Task>(task));
        });

        // Stored together with the task: a restart can come before the import gets the answer to its request.
        if (const auto [info, idx] = FindChecksumItem(c.SS, c.Id.GetTxId(), pathId); info) {
            auto& waits = info->Items.at(idx).WaitTxId;
            c.Changes.OnUndo([info, idx, before = waits](TSchemeShard&) { info->Items.at(idx).WaitTxId = before; });
            waits = c.Id.GetTxId();
            c.Changes.Rows([info, idx](TSchemeShard& ss, NIceDb::TNiceDb& db) { ss.PersistImportItemState(db, *info, idx); });
        }
    }

    static void RemoveTask(TSchemeShard&, NIceDb::TNiceDb& db, const TPathId& pathId) {
        db.Table<Schema::RestoreTasks>().Key(pathId.OwnerId, pathId.LocalPathId).Delete();
    }

    static void SendTasks(TOperationId id, TTxState& tx, TOperationContext& context) {
        auto& ss = *context.SS;
        const auto pathId = tx.TargetPathId;
        auto task = WithTable(ss, pathId, [](auto& table) { return table.RestoreSettings; });
        task.SetTableId(pathId.LocalPathId);

        const auto seqNo = ss.StartRound(tx);
        for (ui32 i = 0; i < tx.Shards.size(); ++i) {
            const auto idx = tx.Shards[i].Idx;
            const auto tabletId = ss.ShardInfos.at(idx).TabletID;
            task.SetShardNum(i);
            if (ss.Tables.contains(pathId)) {
                NKikimrTxDataShard::TFlatSchemeTransaction body;
                ss.FillSeqNo(body, seqNo);
                *body.MutableRestore() = task;
                context.OnComplete.BindMsgToPipe(id, tabletId, idx,
                    ss.MakeDataShardProposal(pathId, id, body.SerializeAsString(), context.Ctx).Release());
            } else {
                NKikimrTxColumnShard::TRestoreTxBody body;
                *body.MutableRestoreTask() = task;
                context.OnComplete.BindMsgToPipe(id, tabletId, idx,
                    ss.MakeColumnShardProposal(pathId, id, seqNo, body.SerializeAsString(), context.Ctx, NKikimrTxColumnShard::TX_KIND_RESTORE).Release());
            }
        }
    }

    static TMaybe<TStringBuf> DigestAlgorithm(TOperationId id, const TTxState& tx, TSchemeShard& ss) {
        const auto [info, idx] = FindChecksumItem(ss, id.GetTxId(), tx.TargetPathId);
        if (!info) {
            return Nothing();
        }
        const auto& checksum = info->Items.at(idx).Metadata.GetTableChecksum();
        return checksum->Error ? Nothing() : MakeMaybe(TStringBuf(checksum->Algorithm));
    }

    static ui64 RequestUnits(ui64 bytes, ui64 rows) {
        return TRUCalculator::BulkUpsert(bytes, rows);
    }

    static bool NeedToBill(TSchemeShard&, const TPathId&) {
        return true;
    }

    static void Finish(TOperationId id, TTxState& tx, TOperationContext& context) {
        NIceDb::TNiceDb db(context.GetDB());
        WithTable(*context.SS, tx.TargetPathId, [&](auto& table) {
            context.SS->PersistCompletedRestore(db, id.GetTxId(), tx, AddResult(table, table.RestoreHistory, id.GetTxId(), tx));
            table.IsRestore = false;
        });
        if (const auto* table = context.SS->Tables.FindPtr(tx.TargetPathId)) {
            context.SS->PersistTableIsRestore(db, tx.TargetPathId, *table);
        } else {
            context.SS->PersistTableIsRestore(db, tx.TargetPathId, context.SS->ColumnTables.at(tx.TargetPathId).GetPtr());
        }
    }
};

} // namespace

DECL_PART_FACTORY(CreateRestore, NTableData::TTransfer<TRestore>)

} // namespace NKikimr::NSchemeShard
