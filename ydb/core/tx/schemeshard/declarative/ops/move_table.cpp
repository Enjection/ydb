#include "copy_move.h"

#include <ydb/core/base/table_index.h>

namespace NKikimr::NSchemeShard {

namespace {

using namespace NDecl;

struct TMoveData {
    TPath Source;
};

// A table or an index has no version of its children.
bool OnlyDirectories(const TPathElement& path) {
    return path.IsDirectory() || path.IsDomainRoot();
}

void ResolveMove(TCheckContext& c, const TString& dstPath) {
    c.Target = TPath::ResolveWithInactive(c.Id, dstPath, c.Raw());
    c.Parent = c.Target.Parent();
}

// The name can be held by a path that the same request drops or moves away.
void CheckName(const TCheckContext& c, const TPath::TChecker& checks, const std::function<void()>& whenHeld) {
    checks.IsAtLocalSchemeShard();
    if (!c.Target.IsResolved()) {
        checks.NotEmpty().NotResolved();
    } else if (c.Target.IsUnderDeleting() || c.Target.IsUnderMoving()) {
        checks.IsUnderTheSameOperation(c.Id.GetTxId());
    } else {
        whenHeld();
    }
    if (checks) {
        checks.DepthLimit().IsValidLeafName(c.UserToken);
    }
}

TChecked<TMoveData> CheckSourceLocks(const TCheckContext& c, const TPath& source) {
    if (TString error; !c.SS.CheckLocks(source->PathId, c.Tx, error)) {
        return TRefusal{NKikimrScheme::StatusMultipleModifications, error};
    }
    return TMoveData{source};
}

void InheritFrom(const TPath& source, TNewPath& path) {
    path.Type = source->PathType;
    path.Owner = source->Owner;
    path.UserAttrs = source->UserAttrs;
    path.Shadow = true;
}

void BeginMove(TApplyContext& c, const TPath& source) {
    c.Changes.EditPath(c.PathId()).ACL = source->ACL;
    c.Changes.LockPath(source->PathId, NKikimrSchemeOp::EPathStateMoving);
    c.Changes.ChildrenChanged(source->ParentPathId);
    c.Changes.Publish(source->PathId);
}

void DropSource(TStepContext& c) {
    c.Changes.SetVersionRule(OnlyDirectories);
    c.Changes.PublishDropped();
    c.Changes.DropPath(c.TxState.SourcePathId, c.TxState.PlanStep);
}

struct TReleaseSource {
    static void Run(TStepContext& c) {
        c.Operation.OnComplete.ReleasePathState(c.Id, c.TxState.SourcePathId, NKikimrSchemeOp::EPathStateNotExist);
    }
};

// Move of a table: the tablets stay, they and the description get a new path.

void FillMove(TStepContext& c, TPath source, NKikimrTxDataShard::TMoveTable& move) {
    source->PathId.ToProto(move.MutablePathId());
    move.SetTableSchemaVersion(c.SS.Tables.at(source->PathId)->AlterVersion + 1);
    c.PathId().ToProto(move.MutableDstPathId());
    move.SetDstPath(c.Target.PathString());

    const auto remap = [&](const TPath& from, const TPath& to) {
        auto& index = *move.AddReMapIndexes();
        from->PathId.ToProto(index.MutableSrcPathId());
        to->PathId.ToProto(index.MutableDstPathId());
    };
    for (const auto& [name, _] : source->GetChildren()) {
        const auto child = source.Child(name);
        if (!child.IsDeleted() && !child.IsSequence()) {
            remap(child, c.Target.Child(name));
        }
    }
    // The posting table of an HNSW index knows the index that owns it.
    if (source->Name == NTableIndex::NKMeans::PostingTable && source.Parent().IsTableIndex(NKikimrSchemeOp::EIndexTypeGlobalHnsw)) {
        remap(source.Parent(), c.Target.Parent());
    }
}

class TProposeMove : public NStep::TBase {
    // Splits that ran at Propose are over now: takes the tablets.
    static void TakeShards(TStepContext& c, const TPathId& source) {
        TVector<TShardIdx> shards;
        if (c.Target->IsTable()) {
            for (const auto* partition : c.SS.Tables.at(source)->GetPartitions()) {
                shards.push_back(partition->ShardIdx);
            }
        } else {
            for (const auto& id : c.SS.ColumnTables.GetVerifiedPtr(source)->GetShardIdsSet()) {
                shards.push_back(c.SS.TabletIdToShardIdx.at(TTabletId(id)));
            }
        }
        for (const auto& shard : shards) {
            c.Changes.UseShard(c.TxState, shard, TTxState::ConfigureParts);
        }
        c.Changes.Rows([id = c.Id](TSchemeShard& ss, NIceDb::TNiceDb& db) { ss.PersistTxState(db, id); });
    }

    static TString Body(TStepContext& c, TMessageSeqNo seqNo) {
        const auto source = SourceOf(c);
        if (c.Target->IsTable()) {
            NKikimrTxDataShard::TFlatSchemeTransaction body;
            c.SS.FillSeqNo(body, seqNo);
            FillMove(c, source, *body.MutableMoveTable());
            return body.SerializeAsString();
        }
        NKikimrTxColumnShard::TSchemaTxBody body;
        c.SS.FillSeqNo(body, seqNo);
        auto& move = *body.MutableMoveTable();
        move.SetSrcPathId(source->PathId.LocalPathId);
        move.SetDstPathId(c.PathId().LocalPathId);
        move.SetDstPath(c.Target.PathString());
        return body.SerializeAsString();
    }

public:
    TProposeMove(TOperationId id, TTxState::ETxState next) : TBase("TProposeMove", id, next) {}

    using TBase::HandleReply;

    bool ProgressState(TOperationContext& context) override {
        TChanges changes(context, Id);
        TStepContext step(context, Id, changes);
        auto& tx = step.TxState;
        if (tx.Shards.empty()) {
            TakeShards(step, tx.SourcePathId);
        }

        const auto seqNo = context.SS->StartRound(tx);
        const auto body = Body(step, seqNo);
        tx.ClearShardsInProgress();
        for (const auto& shard : tx.Shards) {
            auto ev = context.SS->MakeShardProposal(step.Target, Id, seqNo, body, context.Ctx);
            context.OnComplete.BindMsgToPipe(Id, context.SS->ShardInfos.at(shard.Idx).TabletID, shard.Idx, ev.Release());
        }
        tx.UpdateShardsInProgress(TTxState::ConfigureParts);
        changes.Commit();
        return false;
    }

    bool HandleReply(TEvDataShard::TEvProposeTransactionResult::TPtr& ev, TOperationContext& context) override {
        return NTableState::CollectProposeTransactionResults(Id, ev, context);
    }

    bool HandleReply(TEvColumnShard::TEvProposeTransactionResult::TPtr& ev, TOperationContext& context) override {
        return NTableState::CollectProposeTransactionResults(Id, ev, context);
    }
};

struct TMoveTable {
    static constexpr TPartDesc Desc{
        .Name = "TMoveTable",
        .Type = TTxState::TxMoveTable,
        .Kind = EKind::Create,
        .Target = NKikimrSchemeOp::EPathTypeTable, // or a column table, as the source
    };

    struct TDropSource {
        static void Run(TStepContext& c) {
            const auto source = SourceOf(c);
            DropSource(c);
            if (source->IsColumnTable()) {
                c.Changes.Rows([id = source->PathId](TSchemeShard& ss, NIceDb::TNiceDb& db) {
                    ss.PersistColumnTableRemove(db, id, TActivationContext::AsActorContext(), /* skipStatsUpdate */ true);
                });
                return;
            }
            c.Changes.Edit<TTableInfo>(source->PathId).DetachShardsStats();
            c.Changes.Remove<TTableInfo>(source->PathId);
            StartTtl(c);
        }
    };

    using TSteps = TChain<
        NStep::TOwn<TTxState::ConfigureParts, TProposeMove>,
        NStep::TPlan<NStep::EPlan::WithShards>,
        NStep::TWaitPublication,
        NStep::TBarrier<TTxState::DeletePathBarrier, NStep::RenamePathBarrier, TDropSource>,
        NStep::TWaitShards,
        NStep::TLocal<TTxState::Done, TReleaseSource>>;

    static void Resolve(TCheckContext& c) {
        ResolveMove(c, c.Tx.GetMoveTable().GetDstPath());
    }

    static std::optional<TRefusal> CheckRequest(const TCheckContext& c) {
        const auto source = c.Resolve(c.Tx.GetMoveTable().GetSrcPath());
        const auto checks = source.Check();
        checks
            .NotEmpty()
            .NotUnderDomainUpgrade()
            .IsAtLocalSchemeShard()
            .IsResolved()
            .NotDeleted()
            .NotBackupTable()
            .NotReadOnlyColumnTable()
            .NotAsyncReplicaTable()
            .NotUnderTheSameOperation(c.Id.GetTxId())
            .NotUnderOperation();
        if (!checks) {
            return TRefusal::From(checks);
        }

        const auto refuse = [](const char* reason) { return TRefusal{NKikimrScheme::StatusPreconditionFailed, reason}; };
        if (!source->IsTable() && !source->IsColumnTable()) {
            return refuse("Cannot move non-tables");
        }
        if (source->IsColumnTable()) {
            if (source.Parent()->IsOlapStore()) {
                return refuse("TABLESTORE tables cannot be renamed or moved");
            }
            if (!c.SS.ColumnTables.GetVerifiedPtr(source->PathId)->GetUsedTiers().empty()) {
                return refuse("Cannot move a table that has tiering configured");
            }
        }
        if (c.Parent.IsResolved() && c.Parent->IsOlapStore()) {
            return refuse("Moving tables into a TABLESTORE is not supported");
        }
        return std::nullopt;
    }

    static void ParentRule(const TCheckContext& c, const TPath::TChecker& checks) {
        checks
            .NotUnderDomainUpgrade()
            .IsAtLocalSchemeShard()
            .IsResolved()
            .FailOnRestrictedCreateInTempZone(c.Tx.GetAllowCreateInTempDir());
        if (!checks) {
            return;
        }
        if (c.Parent.IsUnderDeleting() || c.Parent.IsUnderMoving() || c.Parent.IsUnderCreating()) {
            checks.IsUnderTheSameOperation(c.Id.GetTxId());
        } else {
            checks.NotUnderOperation();
        }
    }

    static void TargetRule(const TCheckContext& c, const TPath::TChecker& checks) {
        CheckName(c, checks, [&] {
            const auto type = c.Resolve(c.Tx.GetMoveTable().GetSrcPath())->PathType;
            checks
                .NotUnderTheSameOperation(c.Id.GetTxId())
                .FailOnExist(type, !c.Tx.GetFailOnExist());
        });
    }

    static TChecked<TMoveData> Check(const TCheckContext& c) {
        return CheckSourceLocks(c, c.Resolve(c.Tx.GetMoveTable().GetSrcPath()));
    }

    static void NewPath(const TCheckContext&, const TMoveData& move, TNewPath& path) {
        InheritFrom(move.Source, path);
    }

    static TPathId SourcePath(const TCheckContext&, const TMoveData& move) {
        return move.Source->PathId;
    }

    static bool CountsChildren(const TPathElement& parent, bool) {
        return OnlyDirectories(parent);
    }

    static void Apply(TApplyContext& c, TMoveData& move) {
        BeginMove(c, move.Source);
        if (move.Source->IsTable()) {
            WaitForSplits(c, move.Source->PathId);
        }
    }

    static void OnPlan(TStepContext& c) {
        c.Changes.KeepPlanStep(c.Step);
        for (const auto& shard : c.TxState.Shards) {
            c.Changes.MoveShard(shard.Idx, c.PathId());
        }
        if (c.Target->IsTable()) {
            MoveRowTable(c);
        } else {
            auto table = std::make_shared<TColumnTableInfo>(*c.SS.ColumnTables.GetVerifiedPtr(c.TxState.SourcePathId));
            table->AlterVersion += 1;
            c.Changes.Create(c.PathId(), table);
            c.SS.SetPartitioning(c.PathId(), table);
        }
    }

    static void MoveRowTable(TStepContext& c) {
        auto table = TTableInfo::DeepCopy(*c.SS.Tables.at(c.TxState.SourcePathId));
        c.SS.TabletCounters->Cumulative()[COUNTER_TABLE_PARTITIONS_CONSISTENCY_CHECK_TIME_NS].Increment(table->LastVerifyConsistencyTime);
        table->ResetDescriptionCache();
        table->AlterVersion += 1;
        c.Changes.Create(c.PathId(), table);
        AddFormatGauge(c.Changes, *table);
        c.Changes.Rows([id = c.PathId(), table](TSchemeShard& ss, NIceDb::TNiceDb& db) { ss.PersistAllTablePartitionStats(db, id, table); });

        TVector<TTableShardInfo> partitions;
        partitions.reserve(table->GetPartitions().size());
        for (const auto* partition : table->GetPartitions()) {
            partitions.push_back(*partition);
        }
        c.SS.MovePartitioning(c.PathId(), table, std::move(partitions));
    }
};

// Move of an index: only the description. Its tables are other parts of the request.
struct TMoveTableIndex {
    static constexpr TPartDesc Desc{
        .Name = "TMoveTableIndex",
        .Type = TTxState::TxMoveTableIndex,
        .Kind = EKind::Create,
        .Target = NKikimrSchemeOp::EPathTypeTableIndex,
    };

    struct TDropSource {
        static void Run(TStepContext& c) {
            DropSource(c);
            c.Changes.Remove<TTableIndexInfo>(c.TxState.SourcePathId);
        }
    };

    using TSteps = TChain<
        NStep::TPlan<>,
        NStep::TWaitPublication,
        NStep::TBarrier<TTxState::DeletePathBarrier, NStep::RenamePathBarrier, TDropSource>,
        NStep::TLocal<TTxState::Done, TReleaseSource>>;

    static void Resolve(TCheckContext& c) {
        ResolveMove(c, c.Tx.GetMoveTableIndex().GetDstPath());
    }

    static std::optional<TRefusal> CheckRequest(const TCheckContext& c) {
        const auto source = c.Resolve(c.Tx.GetMoveTableIndex().GetSrcPath());
        const auto checks = source.Check();
        checks
            .NotEmpty()
            .NotUnderDomainUpgrade()
            .IsAtLocalSchemeShard()
            .IsResolved()
            .NotDeleted()
            .IsTableIndex()
            .NotUnderTheSameOperation(c.Id.GetTxId())
            .NotUnderDeleting()
            .NotUnderOperation();
        if (!checks) {
            return TRefusal::From(checks);
        }

        const auto table = source.Parent();
        const auto tableChecks = table.Check();
        tableChecks
            .NotUnderDomainUpgrade()
            .IsAtLocalSchemeShard()
            .IsResolved()
            .NotDeleted()
            .NotUnderDeleting()
            .IsCommonSensePath()
            .IsTable()
            .NotAsyncReplicaTable()
            .IsUnderTheSameOperation(c.Id.GetTxId());
        return tableChecks ? std::nullopt : std::make_optional(TRefusal::From(tableChecks));
    }

    static void ParentRule(const TCheckContext& c, const TPath::TChecker& checks) {
        checks
            .NotUnderDomainUpgrade()
            .IsAtLocalSchemeShard()
            .IsResolved()
            .FailOnRestrictedCreateInTempZone(c.Tx.GetAllowCreateInTempDir())
            .IsUnderTheSameOperation(c.Id.GetTxId());
    }

    static void TargetRule(const TCheckContext& c, const TPath::TChecker& checks) {
        CheckName(c, checks, [&] {
            checks
                .IsDeleted()
                .NotUnderOperation()
                .FailOnExist(NKikimrSchemeOp::EPathTypeTable, !c.Tx.GetFailOnExist());
        });
    }

    static TChecked<TMoveData> Check(const TCheckContext& c) {
        return CheckSourceLocks(c, c.Resolve(c.Tx.GetMoveTableIndex().GetSrcPath()));
    }

    static void NewPath(const TCheckContext&, const TMoveData& move, TNewPath& path) {
        InheritFrom(move.Source, path);
    }

    static TPathId SourcePath(const TCheckContext&, const TMoveData& move) {
        return move.Source->PathId;
    }

    static bool CountsChildren(const TPathElement& parent, bool) {
        return OnlyDirectories(parent);
    }

    static void Apply(TApplyContext& c, TMoveData& move) {
        BeginMove(c, move.Source);
        const auto source = c.SS.Indexes.at(move.Source->PathId);
        auto index = TTableIndexInfo::NotExistedYet(source->Type);
        index->AlterData = source->GetNextVersion();
        c.Changes.Create(c.PathId(), index);
    }

    static void OnPlan(TStepContext& c) {
        c.Changes.KeepPlanStep(c.Step);
        const auto created = c.SS.Indexes.at(c.PathId())->AlterData;
        c.Changes.Replace(c.PathId(), created);
    }
};

// The table of a moved index: its DataShards learn the new path of the index.
struct TUpdateMainTableOnIndexMove {
    static constexpr TPartDesc Desc{
        .Name = "TUpdateMainTableOnIndexMove",
        .Type = TTxState::TxUpdateMainTableOnIndexMove,
        .Kind = EKind::Alter,
        .Target = NKikimrSchemeOp::EPathTypeTable,
    };
    using TObject = TTableInfo;

    // The part that moves the index comes later in the same request.
    static const TTxState& FindIndexMove(const TStepContext& c) {
        for (auto id = c.Id;;) {
            ++id.second;
            const auto* tx = c.SS.FindTx(id);
            Y_VERIFY_S(tx, "No part moves an index of the table, operation " << c.Id);
            if (tx->TxType == TTxState::TxMoveTableIndex && c.SS.PathsById.at(tx->SourcePathId)->ParentPathId == c.PathId()) {
                return *tx;
            }
        }
    }

    struct TNotice {
        static void Fill(TStepContext& c, NKikimrTxDataShard::TFlatSchemeTransaction& body) {
            auto& notice = *body.MutableMoveIndex();
            c.PathId().ToProto(notice.MutablePathId());
            notice.SetTableSchemaVersion(c.SS.Tables.at(c.PathId())->AlterVersion + 1);

            const auto& move = FindIndexMove(c);
            const auto& name = c.SS.PathsById.at(move.TargetPathId)->Name;
            auto& remap = *notice.MutableReMapIndex();
            move.SourcePathId.ToProto(remap.MutableSrcPathId());
            move.TargetPathId.ToProto(remap.MutableDstPathId());
            c.Target->GetChildren().at(name).ToProto(remap.MutableReplacedPathId());
            remap.SetDstName(name);
        }
    };

    struct TFinish {
        static void Run(TStepContext& c) {
            auto& table = c.Changes.Edit<TTableInfo>(c.PathId());
            table.AlterVersion += 1;
            c.Changes.Rows([id = c.PathId()](TSchemeShard& ss, NIceDb::TNiceDb& db) { ss.PersistTableAlterVersion(db, id, ss.Tables.at(id)); });
            c.Changes.Publish(c.PathId());
            RaiseChildIndexes(c, c.Target, table.AlterVersion);
        }
    };

    using TSteps = TChain<
        NStep::TProposeToDataShards<TNotice>,
        NStep::TPlan<NStep::EPlan::WithShards>,
        NStep::TBarrier<TTxState::DeletePathBarrier, NStep::RenamePathBarrier, TFinish>,
        NStep::TWaitShards,
        NStep::TDone>;

    static TString Name(const TTxTransaction& tx) {
        return tx.GetAlterTable().GetName();
    }

    static void CheckTarget(const TCheckContext&, const TPath::TChecker& checks) {
        checks.NotAsyncReplicaTable();
    }

    static TChecked<> Check(const TCheckContext& c) {
        if (TString error; !c.SS.CheckLocks(c.Target->PathId, c.Tx, error)) {
            return TRefusal{NKikimrScheme::StatusMultipleModifications, error};
        }
        return TNothing{};
    }

    static void Apply(TApplyContext& c, TNothing&) {
        WaitForSplits(c, c.PathId());
    }

    static void OnPlan(TStepContext& c) {
        c.Changes.KeepPlanStep(c.Step);
    }
};

} // namespace

DECL_PART_FACTORY(CreateMoveTable, TMoveTable)
DECL_PART_FACTORY(CreateMoveTableIndex, TMoveTableIndex)
DECL_PART_FACTORY(CreateUpdateMainTableOnIndexMove, TUpdateMainTableOnIndexMove)

} // namespace NKikimr::NSchemeShard
