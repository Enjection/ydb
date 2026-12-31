#include "changes.h"

#include <ydb/core/base/appdata.h>

namespace NKikimr::NSchemeShard::NDecl {

TChanges::TChanges(TProposeContext& context, TOperationId id)
    : Context(context)
    , Mem(&context.MemChanges)
    , SS(*context.SS)
    , Id(id)
{
}

TChanges::TChanges(TOperationContext& context, TOperationId id)
    : Context(context)
    , Mem(nullptr)
    , SS(*context.SS)
    , Id(id)
{
}

TChanges::~TChanges() {
    Y_DEBUG_ABORT_UNLESS(Committed);
}

NIceDb::TNiceDb& TChanges::Db() {
    Y_ABORT_UNLESS(!Mem, "Propose must not write before the whole request is accepted");
    if (!DirectDb) {
        DirectDb.ConstructInPlace(Context.GetDB());
    }
    return *DirectDb;
}

void TChanges::KeepPath(const TPathId& id) {
    if (KeptPaths.insert(id).second && Mem) {
        Mem->GrabPath(&SS, id);
    }
}

TPathElement& TChanges::EditPath(const TPathId& id) {
    KeepPath(id);
    EditedPaths.insert(id);
    return *SS.PathsById.at(id);
}

TPathId TChanges::CreatePath(TPath& path, const TString& owner, const TNewPath& what) {
    Y_ABORT_UNLESS(Mem);

    const TPath parent = path.Parent();
    const auto id = SS.AllocatePathId();
    KeepPath(parent->PathId); // the list of children lives in the parent
    Mem->GrabNewPath(&SS, id);
    KeptPaths.insert(id);
    EditedPaths.insert(id);

    path.MaterializeLeaf(what.Owner ? what.Owner : owner, id, what.Shadow);

    auto& element = *path.Base();
    element.PathState = what.State;
    element.PathType = what.Type;
    element.CreateTxId = Id.GetTxId();
    element.LastTxId = Id.GetTxId();
    if (!what.ACL.empty()) {
        element.ApplyACL(what.ACL);
    }
    if (what.UserAttrs) {
        element.UserAttrs = what.UserAttrs;
        element.ApplySpecialAttributes();
        AddGauge(COUNTER_USER_ATTRIBUTES_COUNT, what.UserAttrs->Size());
        Rows([id](TSchemeShard& ss, NIceDb::TNiceDb& db) {
            ss.PersistUserAttributes(db, id, nullptr, ss.PathsById.at(id)->UserAttrs);
        });
    }

    const bool system = element.IsSystemDirectory() || element.IsSysView();
    const auto category = what.IsBackup ? EPathCategory::Backup : system ? EPathCategory::System : EPathCategory::Regular;
    auto* ss = &SS;
    EditDomain(id,
        [&](TSubDomainInfo& domain) { domain.IncPathsInside(&SS, 1, category); },
        [ss, category](TSubDomainInfo& domain) { domain.DecPathsInside(ss, 1, category); });

    parent.Base()->IncAliveChildrenPrivate(what.IsBackup);
    if (!what.Quiet && !what.ParentElsewhere) {
        ChildrenChanged(parent->PathId);
    }
    if (parent.Base()->GetAliveChildren() == 1 && !parent.Base()->IsDomainRoot()) {
        if (SS.PathsById.at(parent->ParentPathId)->IsLikeDirectory()) {
            ChildrenChanged(parent->ParentPathId); // "has children" is a part of the listing above
        } else {
            Publish(parent->ParentPathId); // the version of a table is not for its children
        }
    }

    if (const auto gauge = PathGauge(what.Type)) {
        AddGauge(*gauge, 1);
    }
    return id;
}

void TChanges::DropPath(const TPathId& id, TStepId step, bool parentElsewhere) {
    Y_ABORT_UNLESS(!Mem);
    Dropping = true;

    auto& element = EditPath(id);
    Y_ABORT_UNLESS(!element.Dropped());
    const auto category = PathCategory(SS, element);
    const auto parent = SS.PathsById.at(element.ParentPathId);

    element.SetDropped(step, Id.GetTxId());
    SS.ResolveDomainInfo(id)->DecPathsInside(&SS, 1, category);
    parent->DecAliveChildrenPrivate(category == EPathCategory::Backup);
    if (parent->GetAliveChildren() == 0 && !parent->IsDomainRoot() && SS.PathsById.at(parent->ParentPathId)->IsLikeDirectory()) {
        ChildrenChanged(parent->ParentPathId);
    }

    if (const auto gauge = PathGauge(element.PathType)) {
        AddGauge(*gauge, -1);
    }
    AddGauge(COUNTER_USER_ATTRIBUTES_COUNT, -i64(element.UserAttrs->Size()));
    Rows([id](TSchemeShard& ss, NIceDb::TNiceDb& db) {
        const auto path = ss.PathsById.at(id);
        ss.PersistRemoveUserAttributesAlter(db, path);
        ss.PersistUserAttributes(db, id, path->UserAttrs, nullptr);
    });

    if (!parentElsewhere) {
        ChildrenChanged(parent->PathId);
    }
    Publish(id);
}

void TChanges::LockPath(const TPathId& id, TPathElement::EPathState state) {
    auto& element = EditPath(id);
    element.PathState = state;
    element.LastTxId = Id.GetTxId();
    if (state == TPathElement::EPathState::EPathStateDrop) {
        Dropping = true;
        element.DropTxId = Id.GetTxId();
    }
}

void TChanges::ChildrenChanged(const TPathId& parentId) {
    if (!ChangedChildren.insert(parentId).second) {
        return;
    }
    if (!VersionRule || VersionRule(*SS.PathsById.at(parentId))) {
        ++EditPath(parentId).DirAlterVersion;
    }
    Publish(parentId);
}

void TChanges::SetVersionRule(TVersionRule rule) {
    VersionRule = std::move(rule);
}

void TChanges::Publish(const TPathId& id) {
    if (Find(Publications, id) == Publications.end()) {
        Publications.push_back(id);
    }
}

void TChanges::PublishDropped() {
    KeepPublications = true;
}

TShardIdx TChanges::CreateShard(TTxState& tx, TShardInfo&& shard, bool isBackup) {
    Y_ABORT_UNLESS(Mem);

    const auto type = shard.TabletType;
    const auto pathId = shard.PathId;
    shard.CurrentTxId = Id.GetTxId();

    KeepPath(pathId);
    const auto idx = SS.RegisterShardInfo(std::move(shard));
    Mem->GrabNewShard(&SS, idx);
    KeptShards.insert(idx);
    EditedShards.insert(idx);
    tx.Shards.emplace_back(idx, type, TTxState::CreateParts);

    EditPath(pathId).IncShardsInside();
    auto* ss = &SS;
    EditDomain(pathId,
        [&](TSubDomainInfo& domain) { domain.AddInternalShard(idx, &SS, isBackup); },
        [ss, idx](TSubDomainInfo& domain) { domain.RemoveInternalShard(idx, ss); });

    if (const auto gauge = ShardGauge(type)) {
        AddGauge(*gauge, 1);
    }
    return idx;
}

TShardInfo& TChanges::EditShard(const TShardIdx& shard) {
    if (KeptShards.insert(shard).second && Mem) {
        Mem->GrabShard(&SS, shard);
    }
    EditedShards.insert(shard);
    return SS.ShardInfos.at(shard);
}

void TChanges::UseShard(TTxState& tx, const TShardIdx& shard, TTxState::ETxState step) {
    if (KeptShards.insert(shard).second && Mem) {
        Mem->GrabShard(&SS, shard);
    }
    UsedShards.push_back(shard);
    auto& info = SS.ShardInfos.at(shard);
    info.CurrentTxId = Id.GetTxId();
    tx.Shards.emplace_back(shard, info.TabletType, step);
}

void TChanges::UseSharedShard(TTxState& tx, const TShardIdx& shard, TTxState::ETxState step) {
    tx.Shards.emplace_back(shard, SS.ShardInfos.at(shard).TabletType, step);
}

void TChanges::MoveShard(const TShardIdx& shard, const TPathId& to) {
    Y_ABORT_UNLESS(!Mem);
    auto& info = EditShard(shard);
    SS.DecrementPathDbRefCount(info.PathId, "move shard");
    SS.IncrementPathDbRefCount(to, "move shard");
    EditPath(info.PathId).DecShardsInside();
    EditPath(to).IncShardsInside();
    info.PathId = to;
}

void TChanges::CreateLock(const TPathId& id, TTxId owner) {
    Y_ABORT_UNLESS(Mem);
    Mem->GrabNewLongLock(&SS, id);
    SS.LockedPaths[id] = owner;
    AddGauge(COUNTER_LOCKS_COUNT, 1);
    Rows([id, owner](TSchemeShard& ss, NIceDb::TNiceDb& db) { ss.PersistLongLock(db, owner, id); });
}

void TChanges::RemoveLock(const TPathId& id, TTxId owner) {
    Y_ABORT_UNLESS(Mem);
    Mem->GrabLongLock(&SS, id, owner);
    SS.LockedPaths.erase(id);
    AddGauge(COUNTER_LOCKS_COUNT, -1);
    Rows([id](TSchemeShard& ss, NIceDb::TNiceDb& db) { ss.PersistUnLock(db, id); });
}

void TChanges::CreateSnapshot(const TPathId& table, TTxId snapshot) {
    Y_ABORT_UNLESS(Mem);
    Mem->GrabNewTableSnapshot(&SS, table, snapshot);
    SS.AddTableSnapshot(table, snapshot);
    Rows([table, snapshot](TSchemeShard& ss, NIceDb::TNiceDb& db) { ss.PersistSnapshotTable(db, snapshot, table); });
}

void TChanges::SetSnapshotStep(TTxId snapshot, TStepId step) {
    Y_ABORT_UNLESS(!Mem);
    SS.SnapshotsStepIds[snapshot] = step;
    AddGauge(COUNTER_SNAPSHOTS_COUNT, 1);
    Rows([snapshot, step](TSchemeShard& ss, NIceDb::TNiceDb& db) { ss.PersistSnapshotStepId(db, snapshot, step); });
}

void TChanges::RemoveSnapshot(const TPathId& table, TTxId snapshot) {
    Y_ABORT_UNLESS(!Mem);
    SS.RemoveTableSnapshot(table, snapshot);
    AddGauge(COUNTER_SNAPSHOTS_COUNT, -1);
    Rows([table, snapshot](TSchemeShard& ss, NIceDb::TNiceDb& db) { ss.PersistDropSnapshot(db, snapshot, table); });
}

bool TChanges::RaiseIndexVersion(const TPathId& index, ui64 version) {
    Y_ABORT_UNLESS(!Mem);
    auto& info = *SS.Indexes.at(index);
    if (info.AlterVersion >= version) {
        return false;
    }
    info.AlterVersion = version;
    const bool pending = info.AlterData && info.AlterData->AlterVersion < version;
    if (pending) {
        info.AlterData->AlterVersion = version;
    }
    Rows([index, pending](TSchemeShard& ss, NIceDb::TNiceDb& db) {
        if (pending) {
            ss.PersistTableIndexAlterData(db, index);
        }
        ss.PersistTableIndexAlterVersion(db, index, ss.Indexes.at(index));
    });
    return true;
}

TTxState& TChanges::CreateTx(TTxState::ETxType type, const TPathId& target, const TPathId& source) {
    Y_ABORT_UNLESS(Mem && !TxCreated);
    KeepPath(target);
    if (source) {
        KeepPath(source);
    }
    Mem->GrabNewTxState(&SS, Id);
    TxCreated = true;
    return SS.CreateTx(Id, type, target, source);
}

void TChanges::KeepPlanStep(TStepId step) {
    SS.FindTx(Id)->PlanStep = step;
    Rows([id = Id, step](TSchemeShard& ss, NIceDb::TNiceDb& db) { ss.PersistTxPlanStep(db, id, step); });
}

void TChanges::EditDomain(const TPathId& pathId, const std::function<void(TSubDomainInfo&)>& change, std::function<void(TSubDomainInfo&)> undo) {
    const auto domainId = SS.ResolvePathIdForDomain(pathId);
    if (Mem) {
        Mem->OnUndoDomain(domainId, std::move(undo));
    }
    change(*SS.SubDomains.at(domainId));
}

TPathElement& TChanges::EditDomainPath(const TPathId& pathId) {
    const auto domainId = SS.ResolvePathIdForDomain(pathId);
    KeepPath(domainId);
    return *SS.PathsById.at(domainId);
}

void TChanges::AddGauge(ESimpleCounters gauge, i64 delta) {
    Gauges[gauge] += delta;
}

void TChanges::OnUndo(std::function<void(TSchemeShard&)> undo) {
    if (Mem) {
        Mem->OnUndo([undo = std::move(undo)](TSchemeShard* ss) { undo(*ss); });
    }
}

void TChanges::Rows(std::function<void(TSchemeShard&, NIceDb::TNiceDb&)> write) {
    Writes.push_back(std::move(write));
}

void TChanges::Commit() {
    Y_ABORT_UNLESS(!Committed);
    Committed = true;

    auto write = [
        paths = EditedPaths,
        shards = std::move(EditedShards),
        used = std::move(UsedShards),
        save = std::move(Save),
        order = std::move(SaveOrder),
        writes = std::move(Writes),
        tx = TxCreated ? TMaybe<TOperationId>(Id) : Nothing()
    ](TSchemeShard* ss, NIceDb::TNiceDb& db) {
        for (const auto& id : paths) {
            ss->PersistPath(db, id);
        }
        for (const auto& key : order) {
            if (const auto* one = save.FindPtr(key)) {
                (*one)(*ss, db);
            }
        }
        for (const auto& idx : shards) {
            const auto& shard = ss->ShardInfos.at(idx);
            ss->PersistShardMapping(db, idx, shard.TabletID, shard.PathId, shard.CurrentTxId, shard.TabletType);
            ss->PersistChannelsBinding(db, idx, shard.BindedChannels);
        }
        for (const auto& idx : used) {
            ss->PersistShardTx(db, idx, ss->ShardInfos.at(idx).CurrentTxId);
        }
        for (const auto& one : writes) {
            one(*ss, db);
        }
        if (tx) {
            ss->PersistTxState(db, *tx);
        }
    };

    for (const auto& [gauge, delta] : Gauges) {
        SS.TabletCounters->Simple()[gauge].Add(delta);
        // The request can be refused after its rows are written, by the limit of the redo size.
        OnUndo([gauge = gauge, delta = delta](TSchemeShard& ss) { ss.TabletCounters->Simple()[gauge].Sub(delta); });
    }

    if (Mem) {
        Context.DbChanges.Add(std::move(write));
    } else {
        write(&SS, Db());
    }

    for (const auto& id : EditedPaths) {
        SS.ClearDescribePathCaches(SS.PathsById.at(id));
    }
    if (Dropping && !KeepPublications && SS.DisablePublicationsOfDropping) {
        return;
    }
    for (const auto& id : Publications) {
        const auto path = SS.PathsById.at(id);
        SS.ClearDescribePathCaches(path);
        if (path->Dropped() || SS.PathIsActive(id)) {
            Context.OnComplete.PublishToSchemeBoard(Id, id);
        }
    }
}

} // namespace NKikimr::NSchemeShard::NDecl
