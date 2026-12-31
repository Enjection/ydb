#pragma once

#include <ydb/core/tx/schemeshard/declarative/declared.h>

// What the parts that send a notice to the DataShards of a table have in common.
namespace NKikimr::NSchemeShard::NDecl {

// Splits and merges that already run must end first: they change the list of tablets.
inline void WaitForSplits(TApplyContext& c) {
    for (const auto& split : c.SS.Tables.at(c.PathId())->GetSplitOpsInFlight()) {
        c.OnComplete.Dependence(split.GetTxId(), c.Id.GetTxId());
    }
}

// The tablets that the table has now, after the splits.
struct TListPartitions {
    static void Run(TStepContext& c) {
        if (NTableState::CheckPartitioningChangedForTableModification(c.TxState, c.Operation)) {
            NTableState::UpdatePartitioningForTableModification(c.Id, c.TxState, c.Operation);
        }
    }
};

template <class TNotice>
using TNoticeSteps = TChain<
    NStep::TLocal<TTxState::CreateParts, TListPartitions>,
    NStep::TProposeToDataShards<TNotice>,
    NStep::TPlan<NStep::EPlan::WithShards>,
    NStep::TWaitShards,
    NStep::TDone>;

// The notice has this version already.
inline TTableInfo& NextTableVersion(TStepContext& c) {
    const auto id = c.PathId();
    auto& table = c.Changes.Edit<TTableInfo>(id);
    table.AlterVersion += 1;
    c.Changes.Rows([id](TSchemeShard& ss, NIceDb::TNiceDb& db) {
        ss.PersistTableAlterVersion(db, id, ss.Tables.at(id));
    });
    return table;
}

// The snapshot has the id of the transaction that creates it. Its step is known at the plan step.
inline void CreateSnapshot(TApplyContext& c) {
    const auto id = c.PathId();
    const auto txId = c.Id.GetTxId();
    c.SS.AddTableSnapshot(id, txId);
    c.Changes.OnUndo([id, txId](TSchemeShard& ss) { ss.RemoveTableSnapshot(id, txId); });
    c.Changes.Rows([id, txId](TSchemeShard& ss, NIceDb::TNiceDb& db) { ss.PersistSnapshotTable(db, txId, id); });
    c.Changes.AddGauge(COUNTER_SNAPSHOTS_COUNT, 1);
}

inline void PlanSnapshot(TStepContext& c) {
    const auto txId = c.Id.GetTxId();
    c.SS.SnapshotsStepIds[txId] = c.Step;
    c.Changes.Rows([txId, step = c.Step](TSchemeShard& ss, NIceDb::TNiceDb& db) { ss.PersistSnapshotStepId(db, txId, step); });
}

inline void RemoveSnapshot(TStepContext& c, TTxId txId) {
    const auto id = c.PathId();
    c.SS.RemoveTableSnapshot(id, txId);
    c.Changes.Rows([id, txId](TSchemeShard& ss, NIceDb::TNiceDb& db) { ss.PersistDropSnapshot(db, txId, id); });
    c.Changes.AddGauge(COUNTER_SNAPSHOTS_COUNT, -1);
}

} // namespace NKikimr::NSchemeShard::NDecl
