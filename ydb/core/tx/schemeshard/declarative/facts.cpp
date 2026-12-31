#include "facts.h"

namespace NKikimr::NSchemeShard::NDecl {

TKesusInfo::TPtr CloneObject(const TKesusInfo& kesus) {
    TKesusInfo::TPtr copy = new TKesusInfo();
    copy->KesusShardIdx = kesus.KesusShardIdx;
    copy->KesusTabletId = kesus.KesusTabletId;
    copy->Config = kesus.Config;
    copy->Version = kesus.Version;
    if (kesus.AlterConfig) {
        copy->AlterConfig = MakeHolder<Ydb::Coordination::Config>(*kesus.AlterConfig);
    }
    copy->AlterVersion = kesus.AlterVersion;
    return copy;
}

TFileStoreInfo::TPtr CloneObject(const TFileStoreInfo& fs) {
    TFileStoreInfo::TPtr copy = new TFileStoreInfo();
    copy->IndexShardIdx = fs.IndexShardIdx;
    copy->IndexTabletId = fs.IndexTabletId;
    copy->Config = fs.Config;
    copy->Version = fs.Version;
    if (fs.AlterConfig) {
        copy->AlterConfig = MakeHolder<NKikimrFileStore::TConfig>(*fs.AlterConfig);
    }
    copy->AlterVersion = fs.AlterVersion;
    return copy;
}

TTopicInfo::TPtr CloneObject(const TTopicInfo& topic) {
    TTopicInfo::TPtr copy = new TTopicInfo(topic);
    copy->Shards.clear();
    copy->Partitions.clear();
    for (const auto& [idx, shard] : topic.Shards) {
        auto& target = copy->Shards[idx];
        target = new TTopicTabletInfo();
        for (const auto& partition : shard->Partitions) {
            target->Partitions.push_back(new TTopicTabletInfo::TTopicPartitionInfo(*partition));
            copy->Partitions[partition->PqId] = target->Partitions.back().Get();
        }
    }
    return copy;
}

namespace {

// The old functions take the new state from AlterData.
template <class T>
void SaveApplied(T& info, const std::function<void()>& persist) {
    const auto version = info.AlterVersion;
    info.AlterData = new T(info);
    info.AlterVersion = 0;
    persist();
    info.AlterVersion = version;
    info.AlterData = nullptr;
}

} // namespace

void SaveIndex(TSchemeShard& ss, NIceDb::TNiceDb& db, const TPathId& id, TTableIndexInfo& index) {
    if (index.AlterData) {
        ss.PersistTableIndexAlterData(db, id);
    } else {
        SaveApplied(index, [&]() { ss.PersistTableIndex(db, id); });
    }
}

void SaveStream(TSchemeShard& ss, NIceDb::TNiceDb& db, const TPathId& id, TCdcStreamInfo& stream) {
    if (stream.AlterData) {
        ss.PersistCdcStreamAlterData(db, id);
    } else {
        SaveApplied(stream, [&]() { ss.PersistCdcStream(db, id); });
    }
}

void TObjectFacts<TColumnTableInfo>::Set(TSchemeShard& ss, const TPathId& id, TPtr info) {
    if (!ss.ColumnTables.Drop(id)) {
        ss.AcquireOwnDbRef(id, "type info record");
    }
    ss.ColumnTables.BuildNew(id, std::move(info));
}

std::optional<ESimpleCounters> PathGauge(TPathElement::EPathType type) {
    using enum NKikimrSchemeOp::EPathType;
    switch (type) {
    case EPathTypeDir: return COUNTER_DIR_COUNT;
    case EPathTypeRtmrVolume: return COUNTER_RTMR_VOLUME_COUNT;
    case EPathTypeTable: return COUNTER_TABLE_COUNT;
    case EPathTypePersQueueGroup: return COUNTER_PQ_GROUP_COUNT;
    case EPathTypeSubDomain: return COUNTER_SUB_DOMAIN_COUNT;
    case EPathTypeExtSubDomain: return COUNTER_EXTSUB_DOMAIN_COUNT;
    case EPathTypeBlockStoreVolume: return COUNTER_BLOCKSTORE_VOLUME_COUNT;
    case EPathTypeFileStore: return COUNTER_FILESTORE_COUNT;
    case EPathTypeKesus: return COUNTER_KESUS_COUNT;
    case EPathTypeSolomonVolume: return COUNTER_SOLOMON_VOLUME_COUNT;
    case EPathTypeTableIndex: return COUNTER_TABLE_INDEXES_COUNT;
    case EPathTypeColumnStore: return COUNTER_OLAP_STORE_COUNT;
    case EPathTypeColumnTable: return COUNTER_COLUMN_TABLE_COUNT;
    case EPathTypeCdcStream: return COUNTER_CDC_STREAMS_COUNT;
    case EPathTypeSequence: return COUNTER_SEQUENCE_COUNT;
    case EPathTypeReplication: return COUNTER_REPLICATION_COUNT;
    case EPathTypeTransfer: return COUNTER_TRANSFER_COUNT;
    case EPathTypeBlobDepot: return COUNTER_BLOB_DEPOT_COUNT;
    case EPathTypeExternalTable: return COUNTER_EXTERNAL_TABLE_COUNT;
    case EPathTypeExternalDataSource: return COUNTER_EXTERNAL_DATA_SOURCE_COUNT;
    case EPathTypeView: return COUNTER_VIEW_COUNT;
    case EPathTypeResourcePool: return COUNTER_RESOURCE_POOL_COUNT;
    case EPathTypeBackupCollection: return COUNTER_BACKUP_COLLECTION_COUNT;
    case EPathTypeSysView: return COUNTER_SYS_VIEW_COUNT;
    case EPathTypeSecret: return COUNTER_SECRET_COUNT;
    case EPathTypeStreamingQuery: return COUNTER_STREAMING_QUERY_COUNT;
    case EPathTypeTestShardSet: return COUNTER_TEST_SHARD_SET_COUNT;
    case EPathTypeInvalid: return std::nullopt;
    }
    return std::nullopt;
}

std::optional<ESimpleCounters> ShardGauge(ETabletType::EType type) {
    switch (type) {
    case ETabletType::Kesus: return COUNTER_KESUS_SHARD_COUNT;
    case ETabletType::PersQueue: return COUNTER_PQ_SHARD_COUNT;
    case ETabletType::PersQueueReadBalancer: return COUNTER_PQ_RB_SHARD_COUNT;
    case ETabletType::BlockStoreVolume: return COUNTER_BLOCKSTORE_VOLUME_SHARD_COUNT;
    case ETabletType::BlockStorePartition: return COUNTER_BLOCKSTORE_PARTITION_SHARD_COUNT;
    case ETabletType::BlockStorePartition2: return COUNTER_BLOCKSTORE_PARTITION2_SHARD_COUNT;
    case ETabletType::BlockStoreVolumeDirect: return COUNTER_BLOCKSTORE_VOLUME_DIRECT_SHARD_COUNT;
    case ETabletType::BlockStorePartitionDirect: return COUNTER_BLOCKSTORE_PARTITION_DIRECT_SHARD_COUNT;
    case ETabletType::FileStore: return COUNTER_FILESTORE_SHARD_COUNT;
    case ETabletType::KeyValue: return COUNTER_SOLOMON_PARTITIONS_COUNT;
    case ETabletType::RTMRPartition: return COUNTER_RTMR_PARTITIONS_COUNT;
    case ETabletType::SequenceShard: return COUNTER_SEQUENCESHARD_COUNT;
    case ETabletType::ReplicationController: return COUNTER_REPLICATION_CONTROLLER_COUNT;
    case ETabletType::BlobDepot: return COUNTER_BLOB_DEPOT_SHARD_COUNT;
    case ETabletType::ColumnShard: return COUNTER_COLUMN_SHARDS;
    default: return std::nullopt; // counted when Hive answers, see TCreateParts
    }
}

EPathCategory PathCategory(const TSchemeShard& ss, const TPathElement& path) {
    if (ss.IsBackupTable(path.PathId)) {
        return EPathCategory::Backup;
    }
    return path.IsSystemDirectory() || path.IsSysView() ? EPathCategory::System : EPathCategory::Regular;
}

} // namespace NKikimr::NSchemeShard::NDecl
