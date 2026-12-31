#pragma once

#include <ydb/core/tx/schemeshard/schemeshard_impl.h>

#include <ydb/core/protos/counters_schemeshard.pb.h>

namespace NKikimr::NSchemeShard::NDecl {

// How one kind of stored object is found, copied, saved and erased. No default:
// a part with an object that has no row here does not compile.
template <class T>
struct TObjectFacts;

// Copy kept for the undo. Overload it for an object that a plain copy does not isolate.
template <class T>
typename T::TPtr CloneObject(const T& object) {
    if constexpr (std::is_same_v<typename T::TPtr, std::shared_ptr<T>>) {
        return std::make_shared<T>(object);
    } else {
        return new T(object);
    }
}

TKesusInfo::TPtr CloneObject(const TKesusInfo& kesus);
TFileStoreInfo::TPtr CloneObject(const TFileStoreInfo& fs);
TTopicInfo::TPtr CloneObject(const TTopicInfo& topic);

// Access to an object map of SchemeShard.
template <class T, auto MAP>
struct TMapFacts {
    using TPtr = typename T::TPtr;
    static constexpr bool HasGrab = false;

    static TPtr Find(const TSchemeShard& ss, const TPathId& id) { return (ss.*MAP).Value(id, nullptr); }
    static void Set(TSchemeShard& ss, const TPathId& id, TPtr info) { (ss.*MAP).Set(id, std::move(info)); }
    static void Restore(TSchemeShard& ss, const TPathId& id, TPtr info) { (ss.*MAP).RestoreMembershipWithoutRefcount(id, std::move(info)); }
};

#define DECL_FACTS_ROWS(TYPE, SAVE, ERASE)                                                           \
        static void Save([[maybe_unused]] TSchemeShard& ss, [[maybe_unused]] NIceDb::TNiceDb& db,    \
            [[maybe_unused]] const TPathId& id, [[maybe_unused]] const TYPE::TPtr& info) SAVE        \
        static void Erase([[maybe_unused]] TSchemeShard& ss, [[maybe_unused]] NIceDb::TNiceDb& db,   \
            [[maybe_unused]] const TPathId& id) ERASE

// SAVE writes the object with its pending alter. ERASE removes all rows and the map entry.
#define DECL_OBJECT_FACTS(TYPE, MAP, SAVE, ERASE)                                                    \
    template <>                                                                                      \
    struct TObjectFacts<TYPE> : TMapFacts<TYPE, &TSchemeShard::MAP> {                                \
        DECL_FACTS_ROWS(TYPE, SAVE, ERASE)                                                           \
    }

// Objects that other operations take with their own Grab*: one undo stack for both.
#define DECL_OBJECT_FACTS_GRAB(TYPE, MAP, GRAB, SAVE, ERASE)                                         \
    template <>                                                                                      \
    struct TObjectFacts<TYPE> : TMapFacts<TYPE, &TSchemeShard::MAP> {                                \
        static constexpr bool HasGrab = true;                                                        \
        static void Grab(TMemoryChanges& m, TSchemeShard& ss, const TPathId& id) { m.Grab##GRAB(&ss, id); }       \
        static void GrabNew(TMemoryChanges& m, TSchemeShard& ss, const TPathId& id) { m.GrabNew##GRAB(&ss, id); } \
        DECL_FACTS_ROWS(TYPE, SAVE, ERASE)                                                           \
    }

// Metadata.
DECL_OBJECT_FACTS_GRAB(TViewInfo, Views, View,
    { ss.PersistView(db, id); }, { ss.PersistRemoveView(db, id); });
DECL_OBJECT_FACTS_GRAB(TSysViewInfo, SysViews, SysView,
    { ss.PersistSysView(db, id); }, { ss.PersistRemoveSysView(db, id); });
DECL_OBJECT_FACTS_GRAB(TResourcePoolInfo, ResourcePools, ResourcePool,
    { ss.PersistResourcePool(db, id); }, { ss.PersistRemoveResourcePool(db, id); });
DECL_OBJECT_FACTS_GRAB(TBackupCollectionInfo, BackupCollections, BackupCollection,
    { ss.PersistBackupCollection(db, id, info); }, { ss.PersistRemoveBackupCollection(db, id); });
DECL_OBJECT_FACTS_GRAB(TStreamingQueryInfo, StreamingQueries, StreamingQuery,
    { ss.PersistStreamingQuery(db, id); }, { ss.PersistRemoveStreamingQuery(db, id); });
DECL_OBJECT_FACTS_GRAB(TExternalTableInfo, ExternalTables, ExternalTable,
    { ss.PersistExternalTable(db, id); }, { ss.PersistRemoveExternalTable(db, id); });
DECL_OBJECT_FACTS_GRAB(TExternalDataSourceInfo, ExternalDataSources, ExternalDataSource,
    { ss.PersistExternalDataSource(db, id); }, { ss.PersistRemoveExternalDataSource(db, id); });
// The load needs the main row also for a secret that is not created yet.
DECL_OBJECT_FACTS_GRAB(TSecretInfo, Secrets, Secret, {
        ss.PersistSecret(db, id);
        if (info->AlterData) {
            ss.PersistSecretAlter(db, id);
        } else {
            ss.PersistSecretAlterRemove(db, id);
        }
    }, { ss.PersistSecretRemove(db, id); });

// Objects with tablets.
DECL_OBJECT_FACTS(TKesusInfo, KesusInfos, {
        ss.PersistKesusInfo(db, id, info);
        if (info->AlterConfig) {
            ss.PersistAddKesusAlter(db, id, info);
        } else {
            ss.PersistRemoveKesusAlter(db, id);
        }
    }, { ss.PersistRemoveKesusInfo(db, id); });
// The load needs the main row also for a sequence or a replication that is not created yet.
DECL_OBJECT_FACTS_GRAB(TSequenceInfo, Sequences, Sequence, {
        ss.PersistSequence(db, id);
        if (info->AlterData) {
            ss.PersistSequenceAlter(db, id);
        } else {
            ss.PersistSequenceAlterRemove(db, id);
        }
    }, { ss.PersistSequenceRemove(db, id); });
DECL_OBJECT_FACTS_GRAB(TTestShardSetInfo, TestShardSets, TestShardSet,
    { ss.PersistTestShardSet(db, id); }, { ss.PersistRemoveTestShardSet(db, id); });

DECL_OBJECT_FACTS(TSolomonVolumeInfo, SolomonVolumes, {
        ss.PersistSolomonVolume(db, id, info);
        if (info->AlterData) {
            ss.PersistAlterSolomonVolume(db, id, info);
        }
    }, { ss.PersistRemoveSolomonVolume(db, id); });
DECL_OBJECT_FACTS(TRtmrVolumeInfo, RtmrVolumes,
    { ss.PersistRtmrVolume(db, id, info); }, { ss.PersistRemoveRtmrVolume(db, id); });
// Partitions have own rows, PersistBlockStorePartition.
DECL_OBJECT_FACTS(TBlockStoreVolumeInfo, BlockStoreVolumes, {
        ss.PersistBlockStoreVolume(db, id, info);
        if (info->AlterData) {
            ss.PersistAddBlockStoreVolumeAlter(db, id, info->AlterData);
        } else {
            ss.PersistRemoveBlockStoreVolumeAlter(db, id);
        }
    }, { ss.PersistRemoveBlockStoreVolume(db, id); });
DECL_OBJECT_FACTS(TFileStoreInfo, FileStoreInfos, {
        ss.PersistFileStoreInfo(db, id, info);
        if (info->AlterConfig) {
            ss.PersistAddFileStoreAlter(db, id, info);
        } else {
            ss.PersistRemoveFileStoreAlter(db, id);
        }
    }, { ss.PersistRemoveFileStoreInfo(db, id); });
DECL_OBJECT_FACTS(TReplicationInfo, Replications, {
        ss.PersistReplication(db, id, *info);
        if (info->AlterData) {
            ss.PersistReplicationAlter(db, id, *info->AlterData);
        } else {
            ss.PersistReplicationAlterRemove(db, id);
        }
    }, { ss.PersistReplicationRemove(db, id); });
DECL_OBJECT_FACTS(TBlobDepotInfo, BlobDepots,
    { ss.PersistBlobDepot(db, id, *info); }, {
        db.Table<Schema::BlobDepots>().Key(id.LocalPathId).Delete();
        ss.BlobDepots.erase(id);
    });
// Partitions have own rows, PersistPersQueue.
DECL_OBJECT_FACTS(TTopicInfo, Topics, {
        ss.PersistPersQueueGroup(db, id, info);
        if (info->AlterData) {
            ss.PersistAddPersQueueGroupAlter(db, id, info->AlterData);
        } else {
            ss.PersistRemovePersQueueGroupAlter(db, id);
        }
    }, { ss.PersistRemovePersQueueGroup(db, id); });

// Children of a table.
void SaveIndex(TSchemeShard& ss, NIceDb::TNiceDb& db, const TPathId& id, TTableIndexInfo& index);
void SaveStream(TSchemeShard& ss, NIceDb::TNiceDb& db, const TPathId& id, TCdcStreamInfo& stream);
DECL_OBJECT_FACTS_GRAB(TTableIndexInfo, Indexes, Index,
    { SaveIndex(ss, db, id, *info); }, { ss.PersistRemoveTableIndex(db, id); });
DECL_OBJECT_FACTS_GRAB(TCdcStreamInfo, CdcStreams, CdcStream,
    { SaveStream(ss, db, id, *info); }, { ss.PersistRemoveCdcStream(db, id); });

// A table is large and its rows are many. Create() saves all of it. After Edit() write the
// changed rows with Rows(). The undo of Edit() is only for AlterData: change the rest in a step.
template <>
struct TObjectFacts<TTableInfo> : TMapFacts<TTableInfo, &TSchemeShard::Tables> {
    static std::function<void(TSchemeShard&)> Undo(const TPathId& id, const TTableInfo& table) {
        return [id, alter = table.AlterData](TSchemeShard& ss) { ss.Tables.at(id)->AlterData = alter; };
    }
    static void SaveNew(TSchemeShard& ss, NIceDb::TNiceDb& db, const TPathId& id, const TTableInfo::TPtr&) { ss.PersistTable(db, id); }
    static void Save(TSchemeShard&, NIceDb::TNiceDb&, const TPathId&, const TTableInfo::TPtr&) {}
    static void Erase(TSchemeShard& ss, NIceDb::TNiceDb& db, const TPathId& id) {
        ss.PersistRemoveTable(db, id, TActivationContext::AsActorContext());
    }
};

DECL_OBJECT_FACTS(TOlapStoreInfo, OlapStores, {
        ss.PersistOlapStore(db, id, *info);
        if (info->AlterData) {
            ss.PersistOlapStoreAlter(db, id, *info->AlterData);
        } else {
            ss.PersistOlapStoreAlterRemove(db, id);
        }
    }, { ss.PersistOlapStoreRemove(db, id); });

// The storage also keeps an index by column shard: give a new list of shards with Replace().
template <>
struct TObjectFacts<TColumnTableInfo> {
    using TPtr = TColumnTableInfo::TPtr;
    static constexpr bool HasGrab = true;

    static TPtr Find(const TSchemeShard& ss, const TPathId& id) {
        return ss.ColumnTables.contains(id) ? ss.ColumnTables.GetVerifiedPtr(id) : nullptr;
    }
    static void Set(TSchemeShard& ss, const TPathId& id, TPtr info);
    static void Grab(TMemoryChanges& m, TSchemeShard& ss, const TPathId& id) { m.GrabColumnTable(&ss, id); }
    static void GrabNew(TMemoryChanges& m, TSchemeShard& ss, const TPathId& id) { m.GrabNewColumnTable(&ss, id); }
    DECL_FACTS_ROWS(TColumnTableInfo, {
        ss.PersistColumnTable(db, id, *info);
        if (info->AlterData) {
            ss.PersistColumnTableAlter(db, id, *info->AlterData);
        } else {
            ss.PersistColumnTableAlterRemove(db, id);
        }
    }, { ss.PersistColumnTableRemove(db, id, TActivationContext::AsActorContext()); })
};

// Gauge of a path type; the load and UncountNode count the same ones.
std::optional<ESimpleCounters> PathGauge(TPathElement::EPathType type);

// Gauge of a tablet that SchemeShard counts from the moment it asks for it.
std::optional<ESimpleCounters> ShardGauge(ETabletType::EType type);

EPathCategory PathCategory(const TSchemeShard& ss, const TPathElement& path);

} // namespace NKikimr::NSchemeShard::NDecl
