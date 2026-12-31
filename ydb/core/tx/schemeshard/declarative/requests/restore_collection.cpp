#include <ydb/core/tx/schemeshard/declarative/ops/backup_common.h>
#include <ydb/core/tx/schemeshard/declarative/plan.h>
#include <ydb/core/tx/schemeshard/schemeshard__op_traits.h>
#include <ydb/core/tx/schemeshard/schemeshard__operation_change_path_state.h>

#include <ydb/core/base/test_failure_injection.h>

namespace NKikimr::NSchemeShard {

namespace {

using namespace NDecl;
using enum NKikimrScheme::EStatus;

std::optional<TRefusal> InjectedRefusal() {
    static const std::pair<EInjectedFailureType, TRefusal> refusals[] = {
        {EInjectedFailureType::BackupCollectionNotFound, {StatusPathDoesNotExist, "Backup collection not found"}},
        {EInjectedFailureType::BackupChildrenEmpty, {StatusSchemeError, "Backup collection children empty"}},
        {EInjectedFailureType::PathSplitFailure, {StatusInvalidParameter, "Path split failure"}},
        {EInjectedFailureType::IncrementalBackupPathNotResolved, {StatusPathDoesNotExist, "Incremental backup path not resolved"}},
        {EInjectedFailureType::CreateChangePathStateFailed, {StatusMultipleModifications, "Create change path state failed"}},
    };
    for (const auto& [failure, refusal] : refusals) {
        if (AppData()->HasInjectedFailure(static_cast<ui64>(failure))) {
            return refusal;
        }
    }
    return std::nullopt;
}

void PlanPathState(TRequestPlan& plan, const TPlanContext& c, const TString& workingDir, const TString& path, NKikimrSchemeOp::EPathState state) {
    TTxTransaction tx;
    tx.SetOperationType(NKikimrSchemeOp::ESchemeOpChangePathState);
    tx.SetInternal(true);
    tx.SetWorkingDir(workingDir);
    tx.MutableChangePathState()->SetPath(path);
    tx.MutableChangePathState()->SetTargetState(state);
    plan.TryAppend([tx, &context = c.Operation](auto& parts, TOperationId id) {
        return CreateChangePathState(id, tx, context, parts);
    });
}

TPlanned PlanRestore(const TPlanContext& c) {
    if (auto refusal = InjectedRefusal()) {
        return *refusal;
    }
    const auto& dir = c.Tx.GetWorkingDir();
    const auto& name = c.Tx.GetRestoreBackupCollection().GetName();
    const TPath collection = c.Resolve(JoinPath({dir, name}));
    if (auto refusal = NBackup::CheckCollection(collection)) {
        return *refusal;
    }
    if (collection.Base()->GetChildren().empty()) {
        return TRefusal{StatusInvalidParameter, "Nothing to restore"};
    }
    const auto chain = NBackup::FindBackupChain(collection);

    TVector<TString> tables;
    TTxTransaction copy;
    copy.SetOperationType(NKikimrSchemeOp::ESchemeOpCreateConsistentCopyTables);
    copy.SetInternal(true);
    copy.SetWorkingDir(dir);
    for (const auto& entry : c.SS.BackupCollections.at(collection->PathId)->Description.GetExplicitEntryList().GetEntries()) {
        TString error;
        tables.push_back(NBackup::PathInBackup(collection, entry.GetPath(), error));
        if (!tables.back()) {
            return TRefusal{StatusInvalidParameter, error};
        }
        auto& desc = *copy.MutableCreateConsistentCopyTables()->AddCopyTableDescriptions();
        desc.SetSrcPath(JoinPath({dir, name, chain.Full, tables.back()}));
        desc.SetDstPath(entry.GetPath());
        desc.SetAllowUnderSameOperation(true);
        if (chain.Increments) {
            desc.SetTargetPathTargetState(NKikimrSchemeOp::EPathStateIncomingIncrementalRestore);
        }
    }

    TRequestPlan plan;
    plan.TryAppend([copy, &context = c.Operation](auto& parts, TOperationId id) {
        return CreateConsistentCopyTables(id, copy, context, parts);
    });
    for (const auto& increment : chain.Increments) {
        for (const auto& table : tables) {
            const TString path = JoinPath({name, increment, table});
            if (c.Resolve(JoinPath({dir, path})).IsResolved()) {
                PlanPathState(plan, c, dir, path, NKikimrSchemeOp::EPathStateAwaitingOutgoingIncrementalRestore);
            }
        }
    }

    // Without increments too: the client asks for the progress of the restore by this record.
    TTxTransaction control;
    control.SetOperationType(NKikimrSchemeOp::ESchemeOpCreateLongIncrementalRestoreOp);
    control.SetInternal(true);
    control.SetWorkingDir(collection.PathString());
    plan.Add(DECL_PART(CreateLongIncrementalRestoreOpControlPlane), control);
    return plan;
}

TPlanned PlanManyIncrements(const TPlanContext&) {
    return TRefusal{StatusInvalidParameter,
        "ESchemeOpRestoreMultipleIncrementalBackups schema-op dispatch has been retired; "
        "the incremental restore orchestrator now uses the request/response channel "
        "(TEvIncrementalRestoreSrcCreateRequest) instead"};
}

ISubOperation::TPtr RefuseIncrementAtTable(TOperationId id) {
    return CreateReject(id, StatusInvalidParameter,
        "ESchemeOpRestoreIncrementalBackupAtTable is no longer supported; "
        "use the request/response channel for incremental restore");
}

TPlanned PlanTargets(const TPlanContext& c, NKikimrSchemeOp::EPathState dstState, NKikimrSchemeOp::EPathState srcState) {
    if (!c.Tx.HasIncrementalRestoreLockTargets()) {
        return TRefusal{StatusInvalidParameter, "Missing IncrementalRestoreLockTargets in ModifyScheme"};
    }
    const auto& targets = c.Tx.GetIncrementalRestoreLockTargets();
    if (targets.DstPathsSize() + targets.SrcPathsSize() == 0) {
        return TRefusal{StatusInvalidParameter, "IncrementalRestoreLockTargets must specify at least one DstPath or SrcPath"};
    }

    TRequestPlan plan;
    const auto change = [&](const auto& paths, NKikimrSchemeOp::EPathState state) {
        for (const auto& path : paths) {
            PlanPathState(plan, c, path.StartsWith('/') ? TString() : c.Tx.GetWorkingDir(), path, state);
        }
    };
    change(targets.GetDstPaths(), dstState);
    change(targets.GetSrcPaths(), srcState);
    return plan;
}

TPlanned PlanLockTargets(const TPlanContext& c) {
    return PlanTargets(c, NKikimrSchemeOp::EPathStateIncomingIncrementalRestore, NKikimrSchemeOp::EPathStateOutgoingIncrementalRestore);
}

TPlanned PlanUnlockTargets(const TPlanContext& c) {
    return PlanTargets(c, NKikimrSchemeOp::EPathStateNoChanges, NKikimrSchemeOp::EPathStateNoChanges);
}

} // namespace

namespace NOperation {

using TRestoreTag = TSchemeTxTraits<NKikimrSchemeOp::EOperationType::ESchemeOpRestoreBackupCollection>;

template <>
std::optional<THashMap<TString, THashSet<TString>>> GetRequiredPaths<TRestoreTag>(TRestoreTag, const TTxTransaction& tx, const TOperationContext& context) {
    return NBackup::GetRestoreRequiredPaths(tx, tx.GetRestoreBackupCollection().GetName(), context);
}

} // namespace NOperation

DECL_PLANNER(CreateRestoreBackupCollection, PlanRestore)
DECL_PLANNER(CreateIncrementalRestoreLockTargets, PlanLockTargets)
DECL_PLANNER(CreateIncrementalRestoreUnlockTargets, PlanUnlockTargets)
DECL_PLANNER(CreateRestoreMultipleIncrementalBackups, PlanManyIncrements)

ISubOperation::TPtr CreateRestoreIncrementalBackupAtTable(TOperationId id, const TTxTransaction&) {
    return RefuseIncrementAtTable(id);
}

ISubOperation::TPtr CreateRestoreIncrementalBackupAtTable(TOperationId id, TTxState::ETxState, TOperationContext&) {
    return RefuseIncrementAtTable(id);
}

} // namespace NKikimr::NSchemeShard
