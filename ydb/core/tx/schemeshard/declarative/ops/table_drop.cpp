#include <ydb/core/tx/schemeshard/declarative/ops/table.h>

namespace NKikimr::NSchemeShard {

namespace {

using namespace NDecl;

struct TDropAtShards {
    static void Fill(TStepContext& c, NKikimrTxDataShard::TFlatSchemeTransaction& tx) {
        auto& drop = *tx.MutableDropTable();
        drop.SetId_Deprecated(c.PathId().LocalPathId);
        c.PathId().ToProto(drop.MutablePathId());
        drop.SetName(c.Target->Name);
    }
};

struct TEraseTable {
    static void Run(TStepContext& c) {
        c.Changes.Remove<TTableInfo>(c.PathId());
    }
};

struct TDropTable {
    static constexpr TPartDesc Desc{
        .Name = "TDropTable",
        .Type = TTxState::TxDropTable,
        .Kind = EKind::Drop,
        .Target = NKikimrSchemeOp::EPathTypeTable,
    };
    using TObject = void; // splits, statistics and the shards need the record: it is erased after them
    using TSteps = TChain<
        NStep::TProposeToDataShards<TDropAtShards, TTxState::DropParts>,
        NStep::TPlan<NStep::EPlan::WithShards>,
        NStep::TWaitPublication,
        NStep::TDropAtBarrier,
        NStep::TWaitShards,
        NStep::TLocal<TTxState::Done, TEraseTable>>;

    static constexpr auto CountsChildren = NRowTable::CountsChildren;

    // The common rule without IsCommonSensePath: an index also has tables.
    static void TargetRule(const TCheckContext&, const TPath::TChecker& checks) {
        checks
            .NotEmpty()
            .NotUnderDomainUpgrade()
            .IsAtLocalSchemeShard()
            .IsResolved()
            .NotDeleted()
            .IsTable()
            .NotUnderDeleting()
            .NotUnderOperation();
    }

    static void ParentRule(const TCheckContext& c, const TPath::TChecker& checks) {
        checks
            .NotEmpty()
            .IsResolved()
            .NotDeleted();
        if (!checks) {
            return;
        }
        if (!c.Parent->IsTableIndex()) {
            checks
                .IsLikeDirectory()
                .IsCommonSensePath()
                .NotUnderDeleting();
            return;
        }
        checks.IsInsideTableIndexPath();
        // An index build drops its tables many times, other tables go only together with the index.
        if (!NTableIndex::IsBuildImplTable(c.Tx.GetDrop().GetName()) && !c.Tx.GetInternal()) {
            checks
                .IsUnderDeleting()
                .IsUnderTheSameOperation(c.Id.GetTxId());
        }
    }

    static TChecked<> Check(const TCheckContext& c) {
        if (TString error; !c.SS.CheckLocks(c.Target->PathId, c.Tx, error)) {
            return TRefusal{NKikimrScheme::StatusMultipleModifications, error};
        }
        return TNothing{};
    }

    static void Apply(TApplyContext& c, TNothing&) {
        NRowTable::UsePartitions(c, TTxState::DropParts);
    }

    static void OnPlan(TStepContext& c) {
        const i64 shards = c.TxState.Shards.size();
        c.Changes.AddGauge(COUNTER_TABLE_SHARD_ACTIVE_COUNT, -shards);
        c.Changes.AddGauge(COUNTER_TABLE_SHARD_INACTIVE_COUNT, shards);
    }

    static void OnForceDrop(TStepContext& c) {
        if (c.Target->Dropped()) {
            TEraseTable::Run(c); // the last step will not run
        }
    }
};

struct TTruncateAtDataShards {
    static void Fill(TStepContext& c, NKikimrTxDataShard::TFlatSchemeTransaction& tx) {
        auto& truncate = *tx.MutableTruncateTable();
        truncate.SetTableSchemaVersion(c.SS.Tables.at(c.PathId())->AlterVersion + 1);
        c.PathId().ToProto(truncate.MutablePathId());
    }
};

// A row table and a column table have the same stored type.
class TTruncateAtShards : public NStep::TProposeToDataShards<TTruncateAtDataShards>::TState {
    using TRowTable = NStep::TProposeToDataShards<TTruncateAtDataShards>::TState;

public:
    using TRowTable::TRowTable;
    using TRowTable::HandleReply;

    bool ProgressState(TOperationContext& context) override {
        auto& tx = *context.SS->FindTx(Id);
        if (context.SS->Tables.contains(tx.TargetPathId)) {
            return TRowTable::ProgressState(context);
        }

        const auto seqNo = context.SS->StartRound(tx);
        NKikimrTxColumnShard::TSchemaTxBody body;
        context.SS->FillSeqNo(body, seqNo);
        body.MutableTruncateTable()->SetPathId(tx.TargetPathId.LocalPathId);

        tx.ClearShardsInProgress();
        for (const auto& shard : tx.Shards) {
            auto event = context.SS->MakeColumnShardProposal(tx.TargetPathId, Id, seqNo, body.SerializeAsString(), context.Ctx);
            context.OnComplete.BindMsgToPipe(Id, context.SS->ShardInfos.at(shard.Idx).TabletID, shard.Idx, event.Release());
        }
        tx.UpdateShardsInProgress();
        return false;
    }

    bool HandleReply(TEvColumnShard::TEvProposeTransactionResult::TPtr& ev, TOperationContext& context) override {
        return NTableState::CollectProposeTransactionResults(Id, ev, context);
    }
};

struct TTruncateTable {
    static constexpr TPartDesc Desc{
        .Name = "TTruncateTable",
        .Type = TTxState::TxTruncateTable,
        .Kind = EKind::Alter,
    };
    using TSteps = TChain<
        NStep::TOwn<TTxState::ConfigureParts, TTruncateAtShards>,
        NStep::TPlan<NStep::EPlan::WithShards>,
        NStep::TWaitShards,
        NStep::TDone>;

    static void Resolve(TCheckContext& c) {
        c.Target = c.Resolve(JoinPath({c.Tx.GetWorkingDir(), c.Tx.GetTruncateTable().GetTableName()}));
        if (c.Target.IsResolved() && !c.Target->IsRoot()) {
            c.Parent = c.Target.Parent();
        }
    }

    static void TargetRule(const TCheckContext& c, const TPath::TChecker& checks) {
        checks
            .IsResolved()
            .NotEmpty()
            .NotUnderDomainUpgrade()
            .NotDeleted()
            .NotBackupTable()
            .NotUnderTheSameOperation(c.Id.GetTxId())
            .NotUnderOperation();
    }

    static TChecked<> Check(const TCheckContext& c) {
        using enum NKikimrScheme::EStatus;
        if (c.Target->IsColumnTable()) {
            if (!AppData()->FeatureFlags.GetEnableTruncateColumnTable()) {
                return TRefusal{StatusPreconditionFailed, "TRUNCATE TABLE is not supported for column tables"};
            }
            const auto checks = c.Target.Check();
            checks
                .NotReadOnlyColumnTable()
                .NotUnderDeleting();
            if (!checks) {
                return TRefusal::From(checks);
            }
            const auto table = c.SS.ColumnTables.GetVerified(c.Target->PathId);
            if (!table->IsStandalone()) {
                return TRefusal{StatusPreconditionFailed, "TRUNCATE TABLE is not supported for column tables in a column store"};
            }
            if (!table->GetUsedTiers().empty()) {
                return TRefusal{StatusPreconditionFailed, "Cannot truncate column table with tiering"};
            }
        } else if (!c.Target->IsTable()) {
            return TRefusal{StatusPreconditionFailed, "TRUNCATE TABLE is only supported for tables and column tables"};
        }
        if (TString error; !c.SS.CheckLocks(c.Target->PathId, c.Tx, error)) {
            return TRefusal{StatusMultipleModifications, error};
        }
        return TNothing{};
    }

    static void Apply(TApplyContext& c, TNothing&) {
        if (c.Target->IsTable()) {
            return NRowTable::UsePartitions(c, TTxState::ConfigureParts);
        }
        for (const auto& shard : c.SS.ColumnTables.GetVerified(c.PathId())->BuildOwnedColumnShardsVerified()) {
            c.Changes.UseShard(*c.TxState, shard, TTxState::ConfigureParts);
        }
        c.Changes.Publish(c.PathId());
    }

    static void OnPlan(TStepContext& c) {
        if (c.Target->IsColumnTable()) {
            ++c.Changes.Edit<TColumnTableInfo>(c.PathId()).AlterVersion;
            return;
        }
        ++c.Changes.Edit<TTableInfo>(c.PathId()).AlterVersion;
        c.Changes.Rows([&c](TSchemeShard& ss, NIceDb::TNiceDb& db) {
            const auto table = ss.Tables.at(c.PathId());
            ss.PersistTableAlterVersion(db, c.PathId(), table);
            if (!c.Target.Parent()->IsTableIndex()) {
                NTableIndexVersion::SyncChildIndexVersions(c.Target.Base(), table, table->AlterVersion, c.Id, c.Operation, db);
            }
        });
    }
};

} // namespace

DECL_PART_FACTORY(CreateDropTable, TDropTable)
DECL_PART_FACTORY(CreateTruncateTable, TTruncateTable)

bool CreateDropTable(TOperationId id, const TTxTransaction& tx, TOperationContext&, TVector<ISubOperation::TPtr>& result) {
    result.push_back(CreateDropTable(NextPartId(id, result), tx));
    return true;
}

} // namespace NKikimr::NSchemeShard
