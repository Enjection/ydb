#pragma once

#include "facts.h"

#include <ydb/core/tx/schemeshard/schemeshard__operation_part.h>

namespace NKikimr::NSchemeShard::NDecl {

struct TNewPath {
    TPathElement::EPathType Type;
    TPathElement::EPathState State = TPathElement::EPathState::EPathStateCreate;
    TString ACL;
    TString Owner; // empty: the sender of the request
    TUserAttributes::TPtr UserAttrs;
    bool IsBackup = false;
    bool Shadow = false; // the name is still held by another path
    bool Quiet = false; // the parent learns about it at the plan step
    bool ParentElsewhere = false; // the parent gets no version and no publication here
};

// All changes of one part in one local transaction.
// In Propose it keeps the undo and defers rows until the request is accepted.
// In a step there is no undo, and Commit() writes at once.
class TChanges : TNonCopyable {
public:
    TChanges(TProposeContext& context, TOperationId id);
    TChanges(TOperationContext& context, TOperationId id);
    ~TChanges();

    // Objects by path. The first edit keeps the old value, the row is written once.
    template <class T>
    T& Edit(const TPathId& id) {
        const auto object = TObjectFacts<T>::Find(SS, id);
        Y_ABORT_UNLESS(object);
        Track<T>(id);
        return *object;
    }

    template <class TPtr, class T = std::decay_t<decltype(*std::declval<TPtr>())>>
    T& Create(const TPathId& id, TPtr object) {
        Y_ABORT_UNLESS(object && !TObjectFacts<T>::Find(SS, id));
        return Set<T>(id, std::move(object));
    }

    template <class TPtr, class T = std::decay_t<decltype(*std::declval<TPtr>())>>
    T& Replace(const TPathId& id, TPtr object) {
        Y_ABORT_UNLESS(object && TObjectFacts<T>::Find(SS, id));
        return Set<T>(id, std::move(object));
    }

    // Only in a step: rows of a removed object cannot come back.
    template <class T>
    void Remove(const TPathId& id) {
        Y_ABORT_UNLESS(!Mem);
        Save.erase(Key<T>(id));
        TObjectFacts<T>::Erase(SS, Db(), id);
    }

    // Paths.
    TPathElement& EditPath(const TPathId& id);
    void KeepPath(const TPathId& id); // undo only, no row
    TPathId CreatePath(TPath& path, const TString& owner, const TNewPath& what);
    void DropPath(const TPathId& id, TStepId step, bool parentElsewhere = false); // only in a step
    void LockPath(const TPathId& id, TPathElement::EPathState state); // the owner is this transaction

    // Version and publication.
    // Which paths get a new version when their children change; the others are only published. Default: all.
    using TVersionRule = std::function<bool(const TPathElement&)>;
    void SetVersionRule(TVersionRule rule);
    void ChildrenChanged(const TPathId& parentId);
    void Publish(const TPathId& id);
    void PublishDropped(); // also when publications of drops are switched off: more than a drop happens here

    // Tablets.
    TShardIdx CreateShard(TTxState& tx, TShardInfo&& shard, bool isBackup = false);
    void UseShard(TTxState& tx, const TShardIdx& shard, TTxState::ETxState step);      // the tablet belongs to the path
    void UseSharedShard(TTxState& tx, const TShardIdx& shard, TTxState::ETxState step); // it serves other paths too
    TShardInfo& EditShard(const TShardIdx& shard);
    void MoveShard(const TShardIdx& shard, const TPathId& to); // only in a step

    // Long locks of a path. They outlive the operation.
    void CreateLock(const TPathId& id, TTxId owner);
    void RemoveLock(const TPathId& id, TTxId owner);

    // Snapshots of a table.
    void CreateSnapshot(const TPathId& table, TTxId snapshot);
    void SetSnapshotStep(TTxId snapshot, TStepId step); // only in a step
    void RemoveSnapshot(const TPathId& table, TTxId snapshot); // only in a step

    // An index is never older than its table. Returns false if there is nothing to do. Only in a step.
    bool RaiseIndexVersion(const TPathId& index, ui64 version);

    // Transaction.
    TTxState& CreateTx(TTxState::ETxType type, const TPathId& target, const TPathId& source = InvalidPathId);
    void KeepPlanStep(TStepId step); // for a later step of this part

    // Database of a path. The undo is the opposite change, not a copy.
    void EditDomain(const TPathId& pathId, const std::function<void(TSubDomainInfo&)>& change, std::function<void(TSubDomainInfo&)> undo);

    // Path of the database, for the space it has given out. Undo only: this space is not stored.
    TPathElement& EditDomainPath(const TPathId& pathId);

    void AddGauge(ESimpleCounters gauge, i64 delta);

    // Memory without a table of facts. Say how to take it back.
    void OnUndo(std::function<void(TSchemeShard&)> undo);
    // Rows without a table of facts. Runs once, after all changes of the transaction.
    void Rows(std::function<void(TSchemeShard&, NIceDb::TNiceDb&)> write);

    void Commit();

private:
    using TWrite = std::function<void(TSchemeShard&, NIceDb::TNiceDb&)>;
    using TKey = std::pair<const void*, TPathId>;

    template <class T>
    static TKey Key(const TPathId& id) {
        static const char tag = 0;
        return {&tag, id};
    }

    template <class T>
    T& Set(const TPathId& id, typename T::TPtr object) {
        Track<T>(id);
        TObjectFacts<T>::Set(SS, id, object);
        return *object;
    }

    template <class T>
    void Track(const TPathId& id) {
        using TFacts = TObjectFacts<T>;
        const auto old = TFacts::Find(SS, id);
        if (!Save.emplace(Key<T>(id), [id, isNew = !old](TSchemeShard& ss, NIceDb::TNiceDb& db) {
                const auto object = TFacts::Find(ss, id);
                if (!object) {
                    return;
                }
                if constexpr (requires { TFacts::SaveNew(ss, db, id, object); }) {
                    if (isNew) {
                        return TFacts::SaveNew(ss, db, id, object);
                    }
                }
                TFacts::Save(ss, db, id, object);
            }).second)
        {
            return;
        }
        SaveOrder.push_back(Key<T>(id));

        if (!Mem) {
            return;
        }
        KeepPath(id); // the path counts references of the object
        if constexpr (TFacts::HasGrab) {
            old ? TFacts::Grab(*Mem, SS, id) : TFacts::GrabNew(*Mem, SS, id);
        } else {
            if constexpr (requires { TFacts::Undo(id, *old); }) {
                if (old) {
                    return OnUndo(TFacts::Undo(id, *old));
                }
            }
            typename T::TPtr copy = old ? CloneObject(*old) : nullptr;
            Mem->OnUndo([id, copy](TSchemeShard* ss) { TFacts::Restore(*ss, id, copy); });
        }
    }

    NIceDb::TNiceDb& Db();

    TOperationContext& Context;
    TMemoryChanges* const Mem;
    TSchemeShard& SS;
    const TOperationId Id;

    TMaybe<NIceDb::TNiceDb> DirectDb;
    TVersionRule VersionRule;
    THashSet<TPathId> KeptPaths;
    TSet<TPathId> EditedPaths;
    TSet<TShardIdx> KeptShards;
    TSet<TShardIdx> EditedShards;
    TVector<TShardIdx> UsedShards; // only the transaction changes: a table can have thousands of them
    THashSet<TPathId> ChangedChildren;
    TVector<TPathId> Publications;
    TMap<TKey, TWrite> Save;
    TVector<TKey> SaveOrder;
    TVector<TWrite> Writes;
    TMap<ESimpleCounters, i64> Gauges;
    bool TxCreated = false;
    bool Dropping = false;
    bool KeepPublications = false;
    bool Committed = false;
};

} // namespace NKikimr::NSchemeShard::NDecl
