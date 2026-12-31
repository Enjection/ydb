#pragma once

#include <ydb/core/tx/schemeshard/declarative/declared.h>
#include <ydb/core/tx/schemeshard/schemeshard_billing_helpers.h>

#include <ydb/core/metering/metering.h>

#include <util/generic/algorithm.h>

// Backup and restore of the data of one table. Each shard answers with its own result,
// a failed shard does not fail the operation, and the client can cancel it.
//
// TKind:
//   static constexpr const char* Name;
//   static constexpr TTxState::ETxType Type;
//   static constexpr NKikimrSchemeOp::EPathState PathState;
//   using TCancel = <event>;
//   static const <task>& Task(const TTxTransaction&);
//   static std::optional<TRefusal> Check(const TCheckContext&);
//   static void SaveTask(TApplyContext&);
//   static void RemoveTask(TSchemeShard&, NIceDb::TNiceDb&, const TPathId&);
//   static void SendTasks(TOperationId, TTxState&, TOperationContext&);
//   static TMaybe<TStringBuf> DigestAlgorithm(TOperationId, const TTxState&, TSchemeShard&);
//   static ui64 RequestUnits(ui64 bytes, ui64 rows);
//   static bool NeedToBill(TSchemeShard&, const TPathId&);
//   static void Finish(TOperationId, TTxState&, TOperationContext&);

namespace NKikimr::NSchemeShard::NTableData {

using namespace NDecl;

// Row and column tables have the same fields for tasks and history.
template <class TAction>
decltype(auto) WithTable(TSchemeShard& ss, const TPathId& id, TAction action) {
    if (const auto* table = ss.Tables.FindPtr(id)) {
        return action(**table);
    }
    return action(*ss.ColumnTables.at(id).GetPtr());
}

template <class TTable>
TTableInfo::TBackupRestoreResult& AddResult(TTable& table, TMap<TTxId, TTableInfo::TBackupRestoreResult>& history, TTxId id, TTxState& tx) {
    auto& result = history[id];
    result.StartDateTime = tx.StartTime.Seconds();
    result.CompletionDateTime = TAppData::TimeProvider->Now().Seconds();
    result.TotalShardCount = table.GetPartitions().size();
    result.SuccessShardCount = CountIf(tx.ShardStatuses, [](const auto& item) { return item.second.Success; });
    result.ShardStatuses = std::move(tx.ShardStatuses);
    result.DataTotalSize = tx.DataTotalSize;
    return result;
}

template <class TKind>
void Bill(TOperationId id, const TPathId& pathId, const TShardIdx& shard, ui64 units, TOperationContext& context) {
    const auto database = TPath::Init(TPath::Init(pathId, context.SS).GetPathIdForDomain(), context.SS);
    const auto& attrs = database.Base()->UserAttrs->Attrs;
    if (!context.SS->IsServerlessDomain(database)
        || !attrs.contains("cloud_id") || !attrs.contains("folder_id") || !attrs.contains("database_id")
        || !TKind::NeedToBill(*context.SS, pathId))
    {
        return;
    }
    const auto now = context.Ctx.Now();
    TString record = TBillRecord()
        .Id(TStringBuilder() << id.GetTxId()
            << "-" << pathId.OwnerId << "-" << pathId.LocalPathId
            << "-" << shard.GetOwnerId() << "-" << shard.GetLocalId())
        .CloudId(attrs.at("cloud_id"))
        .FolderId(attrs.at("folder_id"))
        .ResourceId(attrs.at("database_id"))
        .SourceWt(now)
        .Usage(TBillRecord::RequestUnits(Max(ui64(1), units), now))
        .ToString();
    LOG_NOTICE_S(context.Ctx, NKikimrServices::FLAT_TX_SCHEMESHARD, TKind::Name << " " << id << " makes a bill: " << record);
    context.OnComplete.Send(NMetering::MakeMeteringServiceID(), new NMetering::TEvMetering::TEvWriteMeteringJson(std::move(record)));
}

inline void CheckDigest(TTxState::TShardStatus& status, TStringBuf algorithm, bool checkRows) {
    try {
        if (status.DataDigest) {
            status.GetValidatedDataDigest(algorithm, checkRows);
            return;
        }
        status.Error = "shard did not provide a table digest";
    } catch (const std::exception& e) {
        status.Error = e.what();
    }
    status.Success = false;
}

inline void SaveForOldReleases(TOperationId id, TTxState& tx, const TShardIdx& shard, const NKikimrTxDataShard::TShardOpResult& result, TOperationContext& context) {
    NIceDb::TNiceDb db(context.GetDB());
    if (result.GetSuccess()) {
        if (result.HasBytesProcessed()) {
            tx.DataTotalSize += result.GetBytesProcessed();
            db.Table<Schema::TxInFlightV2>().Key(id.GetTxId(), id.GetSubTxId()).Update(
                NIceDb::TUpdate<Schema::TxInFlightV2::DataTotalSize>(tx.DataTotalSize));
        }
    } else if (result.HasExplain()) {
        const auto& explain = result.GetExplain();
        if (context.SS->IsLocalId(shard)) {
            db.Table<Schema::ShardBackupStatus>().Key(id.GetTxId(), shard.GetLocalId()).Update(
                NIceDb::TUpdate<Schema::ShardBackupStatus::Explain>(explain));
        } else {
            db.Table<Schema::MigratedShardBackupStatus>().Key(id.GetTxId(), shard.GetOwnerId(), shard.GetLocalId()).Update(
                NIceDb::TUpdate<Schema::MigratedShardBackupStatus::Explain>(explain));
        }
    }
}

// Takes the report of a shard. True if it was the last one: the transaction is in Done then.
template <class TKind, class TReport>
bool Collect(TOperationId id, const TReport& ev, TOperationContext& context) {
    constexpr bool rowTable = std::is_same_v<TReport, TEvDataShard::TEvSchemaChanged::TPtr>;
    const bool last = NTableState::CollectSchemaChanged(id, ev, context);

    const auto& record = ev->Get()->Record;
    if (!record.GetOpResult().HasSuccess()) {
        return last;
    }
    auto& tx = *context.SS->FindTx(id);
    const auto shard = context.SS->MustGetShardIdx(TTabletId(record.GetOrigin()));
    const auto* accepted = tx.SchemeChangeNotificationReceived.FindPtr(shard);
    if (!accepted) {
        return last;
    }
    if constexpr (rowTable) {
        if (accepted->second != record.GetGeneration()) {
            return last;
        }
    }

    const auto& result = record.GetOpResult();
    if (const auto [it, isNew] = tx.ShardStatuses.try_emplace(shard); isNew) {
        auto& status = it->second;
        status.Success = result.GetSuccess();
        status.Error = result.GetExplain();
        status.BytesProcessed = result.GetBytesProcessed();
        status.RowsProcessed = result.GetRowsProcessed();
        if constexpr (rowTable) {
            if (status.Success) {
                status.DataDigest = result.GetDataDigest();
                if (const auto algorithm = TKind::DigestAlgorithm(id, tx, *context.SS)) {
                    CheckDigest(status, *algorithm, TKind::Type == TTxState::TxRestore);
                }
            }
        }
        NIceDb::TNiceDb db(context.GetDB());
        context.SS->PersistTxShardStatus(db, id, shard, status);
        Bill<TKind>(id, tx.TargetPathId, shard, TKind::RequestUnits(status.BytesProcessed, status.RowsProcessed), context);
    }
    if constexpr (rowTable) {
        SaveForOldReleases(id, tx, shard, result, context);
    }
    return last;
}

template <class TKind>
class TSendTasks : public NStep::TBase {
public:
    TSendTasks(TOperationId id, TTxState::ETxState next) : TBase("TSendTasks", id, next) {}

    using TBase::HandleReply;

    bool ProgressState(TOperationContext& context) override {
        auto& tx = *context.SS->FindTx(Id);
        // A ColumnShard answers after the export, which can be blocked: do not wait for it.
        if (tx.Cancel && context.SS->ColumnTables.contains(tx.TargetPathId)) {
            NIceDb::TNiceDb db(context.GetDB());
            context.SS->ChangeTxState(db, Id, TTxState::Aborting);
            return true;
        }
        tx.ClearShardsInProgress();
        TKind::SendTasks(Id, tx, context);
        tx.UpdateShardsInProgress(TTxState::ConfigureParts);
        return false;
    }

    bool HandleReply(TEvDataShard::TEvProposeTransactionResult::TPtr& ev, TOperationContext& context) override {
        return NTableState::CollectProposeTransactionResults(Id, ev, context);
    }

    bool HandleReply(TEvColumnShard::TEvProposeTransactionResult::TPtr& ev, TOperationContext& context) override {
        return NTableState::CollectProposeTransactionResults(Id, ev, context);
    }
};

// The common plan step, but a shard that reports too early also has a result.
template <class TKind>
struct TPlanAndCollect : NStep::TPlan<NStep::EPlan::WithShards> {
    template <class TPart>
    class TState : public NStep::TPlan<NStep::EPlan::WithShards>::TState<TPart> {
        using TCommon = NStep::TPlan<NStep::EPlan::WithShards>::TState<TPart>;

    public:
        using TCommon::TCommon;
        using TCommon::HandleReply;

        bool HandleReply(TEvDataShard::TEvSchemaChanged::TPtr& ev, TOperationContext& context) override {
            Collect<TKind>(this->Id, ev, context);
            return false;
        }

        bool HandleReply(TEvColumnShard::TEvNotifyTxCompletionResult::TPtr& ev, TOperationContext& context) override {
            Collect<TKind>(this->Id, ev, context);
            return false;
        }
    };

    template <class TPart, TTxState::ETxState Next>
    static TSubOperationState::TPtr Make(TOperationId id) {
        return MakeHolder<TState<TPart>>(id, Next);
    }
};

// Waits for the reports of all shards. After a cancel it tells them to stop and also waits.
template <class TKind, bool Abort>
class TWaitReports : public NStep::TBase {
    template <class TReport>
    bool OnReport(const TReport& ev, TOperationContext& context) const {
        if (!Collect<TKind>(Id, ev, context)) {
            return false;
        }
        TKind::Finish(Id, *context.SS->FindTx(Id), context);
        return true;
    }

public:
    TWaitReports(TOperationId id, TTxState::ETxState next) : TBase(Abort ? "TAborting" : "TWaitReports", id, next) {}

    using TBase::HandleReply;

    bool ProgressState(TOperationContext& context) override {
        auto& tx = *context.SS->FindTx(Id);
        NIceDb::TNiceDb db(context.GetDB());

        tx.ClearShardsInProgress();
        for (auto& shard : tx.Shards) {
            if (shard.Operation < TTxState::ProposedWaitParts) {
                shard.Operation = TTxState::ProposedWaitParts;
                context.SS->PersistUpdateTxShard(db, Id, shard.Idx, shard.Operation);
            }
            const auto tabletId = context.SS->ShardInfos.at(shard.Idx).TabletID;
            if constexpr (Abort) {
                context.OnComplete.BindMsgToPipe(Id, tabletId, shard.Idx,
                    new typename TKind::TCancel(ui64(Id.GetTxId()), tx.TargetPathId.LocalPathId));
            } else {
                if (shard.TabletType == TTabletTypes::ColumnShard) {
                    context.OnComplete.BindMsgToPipe(Id, tabletId, shard.Idx,
                        new TEvColumnShard::TEvNotifyTxCompletion(ui64(Id.GetTxId())));
                }
                context.OnComplete.RouteByTablet(Id, tabletId);
            }
        }
        tx.UpdateShardsInProgress(TTxState::ProposedWaitParts);

        if (!Abort && tx.Cancel) {
            context.SS->ChangeTxState(db, Id, TTxState::Aborting);
            return true;
        }

        tx.AcceptPendingSchemeNotification();
        if (!tx.ShardsInProgress.empty()) {
            return false;
        }
        NTableState::AckAllSchemaChanges(Id, tx, context);
        context.SS->ChangeTxState(db, Id, TTxState::Done);
        TKind::Finish(Id, tx, context);
        return true;
    }

    bool HandleReply(TEvDataShard::TEvSchemaChanged::TPtr& ev, TOperationContext& context) override {
        return OnReport(ev, context);
    }

    bool HandleReply(TEvColumnShard::TEvNotifyTxCompletionResult::TPtr& ev, TOperationContext& context) override {
        return OnReport(ev, context);
    }
};

template <class TKind>
struct TTransfer {
    static constexpr TPartDesc Desc{
        .Name = TKind::Name,
        .Type = TKind::Type,
        .Kind = EKind::Own,
    };
    using TSteps = TChain<
        NStep::TCreateShards,
        NStep::TOwn<TTxState::ConfigureParts, TSendTasks<TKind>>,
        TPlanAndCollect<TKind>,
        NStep::TOwn<TTxState::ProposedWaitParts, TWaitReports<TKind, false>>,
        NStep::TOwn<TTxState::Aborting, TWaitReports<TKind, true>>,
        NStep::TDone>;
    static constexpr bool Branches = true; // Aborting only after a cancel

    static void Resolve(TCheckContext& c) {
        if (const auto& name = TKind::Task(c.Tx).GetTableName(); name && c.Tx.HasWorkingDir()) {
            c.Target = TPath(c.Resolve(c.Tx.GetWorkingDir()).Dive(name));
        }
    }

    static TChecked<> Check(const TCheckContext& c) {
        if (!c.Tx.HasWorkingDir()) {
            return TRefusal{NKikimrScheme::StatusInvalidParameter, "Malformed request: no working dir"};
        }
        if (!TKind::HasTask(c.Tx)) {
            return TRefusal{NKikimrScheme::StatusInvalidParameter, "Malformed request"};
        }
        if (TKind::Task(c.Tx).GetTableName().empty()) {
            return TRefusal{NKikimrScheme::StatusInvalidParameter, "No table name in task"};
        }

        const auto checks = c.Target.Check();
        checks
            .NotEmpty()
            .NotUnderDomainUpgrade()
            .IsAtLocalSchemeShard()
            .IsResolved()
            .Or(&TPath::TChecker::IsTable, &TPath::TChecker::IsColumnTable)
            .NotDeleted()
            .NotUnderOperation();
        if (checks && (!c.Tx.GetInternal() || !c.Tx.HasRestore() || !c.Target.IsImportingReplica())) {
            checks.NotAsyncReplicaTable();
        }
        if (!c.Tx.GetInternal()) {
            checks
                .IsCommonSensePath() // not a table of an index
                .CanBackupTable();
        }
        if (!checks) {
            return TRefusal::From(checks);
        }
        if (auto refusal = TKind::Check(c)) {
            return *refusal;
        }
        if (TString error; !c.SS.CheckLocks(c.Target->PathId, c.Tx, error)) {
            return TRefusal{NKikimrScheme::StatusMultipleModifications, error};
        }
        return TNothing{};
    }

    static void Apply(TApplyContext& c, TNothing&) {
        const auto pathId = c.PathId();
        c.Changes.LockPath(pathId, TKind::PathState);
        auto& tx = c.CreateTx(Desc.Type, pathId);
        const auto use = [&](const TShardIdx& shard) { c.Changes.UseSharedShard(tx, shard, TTxState::ConfigureParts); };
        if (const auto* table = c.SS.Tables.FindPtr(pathId)) {
            for (const auto* partition : (*table)->GetPartitions()) {
                use(partition->ShardIdx);
            }
            for (const auto& split : (*table)->GetSplitOpsInFlight()) {
                c.OnComplete.Dependence(split.GetTxId(), c.Id.GetTxId());
            }
        } else {
            for (const auto& shard : c.SS.ColumnTables.at(pathId)->GetOwnedColumnShardsVerified()) {
                use(TShardIdx::BuildFromProto(shard).DetachResult());
            }
        }
        TKind::SaveTask(c);
    }

    static void OnPlan(TStepContext& c) {
        c.Changes.Rows([id = c.PathId()](TSchemeShard& ss, NIceDb::TNiceDb& db) { TKind::RemoveTask(ss, db, id); });
        c.Changes.Publish(c.PathId());
    }
};

} // namespace NKikimr::NSchemeShard::NTableData
