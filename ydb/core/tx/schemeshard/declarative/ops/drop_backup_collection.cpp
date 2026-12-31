#include <ydb/core/tx/schemeshard/declarative/declared.h>
#include <ydb/core/tx/schemeshard/declarative/plan.h>
#include <ydb/core/tx/schemeshard/schemeshard__backup_collection_common.h>

#include <util/generic/algorithm.h>

namespace NKikimr::NSchemeShard {

namespace {

using namespace NDecl;
using enum NKikimrScheme::EStatus;

// Runs only as the first part of the request below, which has checked the place of the collection.
struct TDropBackupCollection {
    static constexpr TPartDesc Desc{
        .Name = "TDropBackupCollection",
        .Type = TTxState::TxDropBackupCollection,
        .Kind = EKind::Drop,
        .Target = NKikimrSchemeOp::EPathTypeBackupCollection,
    };
    using TObject = TBackupCollectionInfo;
    using TSteps = TChain<NStep::TPlan<>, NStep::TDone>;

    static void Resolve(TCheckContext& c) {
        c.Parent = c.Resolve(c.Tx.GetWorkingDir());
        c.Target = c.Parent.Child(c.Tx.GetDropBackupCollection().GetName());
    }

    static bool IsInside(const TSchemeShard& ss, TPathId id, const TPathId& collectionId) {
        while (const auto* path = ss.PathsById.FindPtr(id)) {
            if (id == collectionId) {
                return true;
            }
            if ((*path)->IsRoot()) {
                break;
            }
            id = (*path)->ParentPathId;
        }
        return false;
    }

    static bool HasActiveBackup(const TSchemeShard& ss, const TPathId& collectionId) {
        for (const auto& [_, tx] : ss.TxInFlight) {
            const bool copies = IsIn({TTxState::TxBackup, TTxState::TxRestore, TTxState::TxCopyTable, TTxState::TxReadOnlyCopyColumnTable}, tx.TxType);
            if (copies && IsInside(ss, tx.TargetPathId, collectionId)) {
                return true;
            }
        }
        return AnyOf(ss.LongIncrementalRestoreOps, [&](const auto& item) { // a restore that has not begun with the increments
            return TPathId::FromProto(item.second.GetBackupCollectionPathId()) == collectionId
                && !ss.IncrementalRestoreStates.contains(ui64(item.first.GetTxId()));
        });
    }

    static TChecked<> Check(const TCheckContext& c) {
        const auto pathId = c.Target->PathId;
        if (HasActiveBackup(c.SS, pathId)) {
            return TRefusal{StatusPreconditionFailed,
                "Cannot drop backup collection while backup or restore operations are active. Please wait for them to complete."};
        }
        for (const auto& [id, tx] : c.SS.TxInFlight) {
            if (tx.TargetPathId == pathId && id.GetTxId() != c.Id.GetTxId()) {
                return TRefusal{StatusMultipleModifications, TStringBuilder() << "Check failed: path: '" << c.Target.PathString()
                    << "', error: another operation is already in progress for this backup collection", pathId, id.GetTxId()};
            }
        }
        return TNothing{};
    }

    static void Apply(TApplyContext&, TNothing&) {
    }

    // The history of restores goes away with the collection.
    static void OnPlan(TStepContext& c) {
        c.Changes.Rows([collectionId = c.PathId()](TSchemeShard& ss, NIceDb::TNiceDb& db) {
            THashSet<ui64> restores;
            for (const auto& [id, state] : ss.IncrementalRestoreStates) {
                if (state.BackupCollectionPathId == collectionId) {
                    restores.insert(id);
                }
            }
            for (const auto& [id, pathId] : ss.PersistedIncrementalRestoreOps) { // finished before the last start too
                if (pathId == collectionId) {
                    restores.insert(id);
                }
            }
            for (const auto id : restores) {
                ss.CleanupIncrementalRestoreItems(id, db, ss.IncrementalRestoreStates.FindPtr(id));
                ss.IncrementalRestoreStates.erase(id);
                ss.LongIncrementalRestoreOps.erase(TOperationId(id, 0));
                db.Table<Schema::IncrementalRestoreState>().Key(id).Delete();
                ss.PersistRemoveLongIncrementalRestoreOp(db, id);
            }
            EraseNodesIf(ss.IncrementalRestoreOperationToState, [&](const auto& item) { return restores.contains(item.second); });
        });
    }
};

std::optional<TRefusal> CheckDrop(const TSchemeShard& ss, const TPath& collection) {
    const auto checks = collection.Check();
    checks
        .NotEmpty()
        .IsResolved()
        .NotDeleted()
        .IsBackupCollection()
        .NotUnderDeleting()
        .NotUnderOperation()
        .IsCommonSensePath();
    if (!checks) {
        auto refusal = TRefusal::From(checks);
        if (collection.IsResolved() && collection->IsBackupCollection() && (collection->PlannedToDrop() || collection->Dropped())) {
            refusal.PathId = collection->PathId;
            refusal.DropTxId = collection->DropTxId;
        }
        return refusal;
    }
    for (const auto& [_, restore] : ss.IncrementalRestoreStates) {
        if (restore.BackupCollectionPathId == collection->PathId && restore.State != TIncrementalRestoreState::EState::Completed) {
            return TRefusal{StatusPreconditionFailed,
                "Cannot drop backup collection while incremental restore operations are active. Please wait for them to complete."};
        }
    }
    return std::nullopt;
}

// The streams that collect changes for increments, of all tables.
void PlanStreams(TRequestPlan& plan, const TPlanContext& c) {
    TMap<TPathId, TVector<TString>> streams;
    for (const auto& [id, stream] : c.SS.CdcStreams) {
        const auto* path = c.SS.PathsById.FindPtr(id);
        if (!path || (*path)->Dropped() || stream->Format != NKikimrSchemeOp::ECdcStreamFormatProto
            || !(*path)->Name.EndsWith("_continuousBackupImpl"))
        {
            continue;
        }
        const auto* table = c.SS.PathsById.FindPtr((*path)->ParentPathId);
        if (table && (*table)->IsTable() && !(*table)->Dropped()) {
            streams[(*path)->ParentPathId].push_back((*path)->Name);
        }
    }
    for (const auto& [tableId, names] : streams) {
        const TPath table = c.Resolve(tableId);
        TTxTransaction tx;
        tx.SetWorkingDir(table.Parent().PathString());
        tx.SetOperationType(NKikimrSchemeOp::ESchemeOpDropCdcStream);
        tx.MutableDropCdcStream()->SetTableName(table.LeafName());
        for (const auto& name : names) {
            tx.MutableDropCdcStream()->AddStreamName(name);
        }
        plan.TryAppend([tx, &context = c.Operation](auto& parts, TOperationId id) {
            return CreateDropCdcStream(id, tx, context, parts);
        });
    }
}

void PlanTables(TRequestPlan& plan, const TPlanContext& c, const TPath& dir) {
    for (const auto& [name, _] : dir.Base()->GetChildren()) {
        const TPath child = dir.Child(name);
        if (child.IsDeleted()) {
            continue;
        }
        if (child->IsDirectory()) {
            PlanTables(plan, c, child);
        } else if (child->IsTable()) {
            TTxTransaction tx;
            tx.SetWorkingDir(dir.PathString());
            tx.SetOperationType(NKikimrSchemeOp::ESchemeOpDropTable);
            tx.MutableDrop()->SetName(name);
            plan.TryAppend([tx, &context = c.Operation](auto& parts, TOperationId id) {
                return CreateDropTable(id, tx, context, parts);
            });
        }
    }
}

TPlanned PlanDrop(const TPlanContext& c) {
    const auto& name = c.Tx.GetDropBackupCollection().GetName();
    if (name.empty()) {
        return TRefusal{StatusInvalidParameter, "Backup collection name cannot be empty"};
    }
    auto response = MakeHolder<TProposeResponse>(StatusAccepted, ui64(c.Id.GetTxId()), c.SS.TabletID());
    const auto paths = NBackup::ResolveBackupCollectionPaths(c.Tx.GetWorkingDir(), name, false, c.Operation, response);
    if (!paths) {
        return TRefusal{response->Record.GetStatus(), response->Record.GetReason()};
    }
    const TPath& collection = paths->DstPath;
    if (auto refusal = CheckDrop(c.SS, collection)) {
        return *refusal;
    }

    TTxTransaction drop = c.Tx; // the name can be an absolute path
    drop.SetWorkingDir(collection.Parent().PathString());
    drop.MutableDropBackupCollection()->SetName(collection.LeafName());

    TRequestPlan plan;
    plan.Add(DECL_PART(CreateDropBackupCollection), drop);
    PlanStreams(plan, c);
    PlanTables(plan, c, collection);
    return plan;
}

} // namespace

DECL_PART_FACTORY(CreateDropBackupCollection, TDropBackupCollection)
DECL_PLANNER(CreateDropBackupCollectionCascade, PlanDrop)

} // namespace NKikimr::NSchemeShard
