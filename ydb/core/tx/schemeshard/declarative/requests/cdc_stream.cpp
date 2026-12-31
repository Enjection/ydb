#include "cdc_stream.h"

#include <ydb/core/tx/schemeshard/common/validation.h>
#include <ydb/core/tx/schemeshard/declarative/ops/cdc_stream.h>
#include <ydb/core/tx/schemeshard/schemeshard__operation_create_cdc_stream.h>

#include <ydb/core/base/appdata.h>
#include <ydb/core/engine/mkql_proto.h>
#include <ydb/core/protos/generated_column.pb.h>
#include <ydb/core/scheme/scheme_types_proto.h>

namespace NKikimr::NSchemeShard {

namespace {

using namespace NDecl;
using enum NKikimrScheme::EStatus;

bool ReplicationSupports(const NKikimrSchemeOp::TCdcStreamDescription& desc, const TString& capability) {
    const auto* attr = FindIfPtr(desc.GetUserAttributes(), [](const auto& a) { return a.GetKey() == ATTR_ASYNC_REPLICATION; });
    NJson::TJsonValue value;
    return attr && attr->HasValue() && NJson::ReadJsonFastTree(attr->GetValue(), &value) && value[capability].GetBoolean();
}

bool UseKeyRangePartitioning(const NKikimrSchemeOp::TCdcStreamDescription& desc, ui64 tablePartitions, ui64 maxShardsInPath,
    const TFeatureFlags& flags)
{
    if (!flags.GetEnableCdcKeyRangePartitioning() || !ReplicationSupports(desc, "supports_key_range_autopartitioning")) {
        return false;
    }
    const NCdc::TCdcPqPartParams params{.TotalGroupCount = static_cast<ui32>(tablePartitions)};
    return desc.GetResolvedTimestampsIntervalMs() > 0 || params.ShardsToCreate() <= maxShardsInPath;
}

} // namespace

namespace NCdc {

std::pair<std::optional<NKikimrSchemeOp::ECdcStreamPartitioningMode>, TString> ChoosePartitioningMode(
    const NKikimrSchemeOp::TCreateCdcStream& op, ui64 tablePartitionCount, ui64 maxShardsInPath, const TFeatureFlags& featureFlags)
{
    if (!UseKeyRangePartitioning(op.GetStreamDescription(), tablePartitionCount, maxShardsInPath, featureFlags)) {
        return {NKikimrSchemeOp::ECdcStreamPartitioningModeDirect, TString()};
    }
    if (op.HasTopicPartitions() || op.GetTopicAutoPartitioning()) {
        return {std::nullopt,
            "TopicPartitions and TopicAutoPartitioning are not supported for CDC streams with key range partitioning"};
    }
    return {NKikimrSchemeOp::ECdcStreamPartitioningModeKeyRange, TString()};
}

ui64 TCdcPqPartParams::ShardsToCreate() const {
    return TTopicInfo::ExpectedShardCount(TotalGroupCount, PartitionPerTablet) + 1;
}

TCdcPqPartParams MakeCdcPqPartParams(const NKikimrSchemeOp::TCreateCdcStream& op, ui64 tablePartitionCount,
    ui64 maxShardsInPath, const TFeatureFlags& featureFlags)
{
    // The shard limit of a path also limits how far the topic can split.
    const ui64 limit = std::min<ui64>(maxShardsInPath, Max<ui32>());

    if (UseKeyRangePartitioning(op.GetStreamDescription(), tablePartitionCount, maxShardsInPath, featureFlags)) {
        const auto total = static_cast<ui32>(tablePartitionCount);
        return {
            .TotalGroupCount = total,
            .KeyRangeAutoPartitioning = true,
            .MinPartitionCount = total,
            .MaxPartitionCount = static_cast<ui32>(std::max<ui64>(total, limit)),
        };
    }

    const auto total = static_cast<ui32>(op.HasTopicPartitions() ? op.GetTopicPartitions() : tablePartitionCount);
    if (!ReplicationSupports(op.GetStreamDescription(), "supports_topic_autopartitioning")) {
        return {.TotalGroupCount = total};
    }

    // An explicit count is also the minimum, and only the shard limit applies to it.
    const ui64 maxParts = std::min<ui64>(std::max<ui64>(tablePartitionCount * 16, 50), limit);
    const ui64 count = std::min<ui64>(total, maxParts);
    const ui64 minParts = op.HasTopicPartitions() ? count : std::min<ui64>(std::max<ui64>(tablePartitionCount / 16, 1), limit / 4);
    return {
        .TotalGroupCount = static_cast<ui32>(count),
        .ReplicationAutoPartitioning = true,
        .MinPartitionCount = static_cast<ui32>(minParts),
        .MaxPartitionCount = static_cast<ui32>(maxParts),
    };
}

} // namespace NCdc

namespace {

// Topic of a stream.

void FillPartitionStrategy(NKikimrPQ::TPQTabletConfig& config, ui32 min, ui32 max) {
    auto& strategy = *config.MutablePartitionStrategy();
    strategy.SetPartitionStrategyType(NKikimrPQ::TPQTabletConfig_TPartitionStrategyType_CAN_SPLIT);
    strategy.SetMinPartitionCount(min);
    strategy.SetMaxPartitionCount(max);
    strategy.SetScaleThresholdSeconds(30);
}

// The topic has the key of the table, and its first partitions have the given bounds.
void FillKeyPartitions(NKikimrSchemeOp::TPersQueueGroupDescription& desc, const TTableInfo& table, const TVector<TString>& boundaries) {
    for (const auto tag : table.KeyColumnIds) {
        const auto& column = table.Columns.at(tag);
        auto& key = *desc.MutablePQTabletConfig()->AddPartitionKeySchema();
        key.SetName(column.Name);
        const auto type = NScheme::ProtoColumnTypeFromTypeInfoMod(column.PType, column.PTypeMod);
        key.SetTypeId(type.TypeId);
        if (type.TypeInfo) {
            *key.MutableTypeInfo() = *type.TypeInfo;
        }
    }
    for (const auto& serialized : boundaries) {
        const TSerializedCellVec bound(serialized);
        auto& tuple = *desc.AddPartitionBoundaries();
        for (size_t i = 0; i < bound.GetCells().size(); ++i) {
            TString error;
            const auto type = table.Columns.at(table.KeyColumnIds.at(i)).PType;
            Y_ABORT_UNLESS(NMiniKQL::CellToValue(type, bound.GetCells()[i], *tuple.AddTuple(), error),
                "Failed to build key tuple at position %zu error: %s", i, error.data());
        }
    }
}

// Bounds that a restored static topic had.
TChecked<TVector<TString>> ParseSavedBoundaries(const TTableInfo& table, const NKikimrSchemeOp::TCreateCdcStream& op) {
    TVector<NScheme::TTypeInfo> types;
    for (const auto id : table.KeyColumnIds) {
        types.push_back(table.Columns.at(id).PType);
    }

    TVector<TString> result;
    TVector<TCell> previous(types.size());
    TVector<TCell> key;
    for (const auto& bound : op.GetTopicPartitionBoundaries()) {
        if (!TSerializedCellVec::TryParseCells(bound, key)) {
            return TRefusal{StatusInvalidParameter, TStringBuilder()
                << "Cannot decode CDC topic partition boundary at position " << result.size()};
        }
        if (key.size() < types.size()) { // the table key may have got more columns since then
            key.resize(types.size());
        }
        if (!NValidation::IsValidTableKey(key, types)) {
            return TRefusal{StatusInvalidParameter, TStringBuilder()
                << "Invalid CDC topic partition boundary at position " << result.size()};
        }
        if (CompareTypedCellVectors(previous.data(), key.data(), types.data(), types.size()) >= 0) {
            return TRefusal{StatusInvalidParameter, TStringBuilder()
                << "CDC topic partition boundaries must increase at position " << result.size()};
        }
        previous.swap(key);
        result.push_back(bound);
    }
    return result;
}

TChecked<TVector<TString>> ChooseBoundaries(const TTableInfo& table, const NKikimrSchemeOp::TCreateCdcStream& op) {
    if (op.TopicPartitionBoundariesSize()) {
        return ParseSavedBoundaries(table, op);
    }
    if (!op.HasTopicPartitions()) {
        return GetTableBoundaries(table);
    }
    TVector<TString> result;
    const auto firstKeyType = table.Columns.at(table.KeyColumnIds.at(0)).PType;
    if (TString error; !TSchemeShard::FillUniformPartitioning(result, table.KeyColumnIds.size(), firstKeyType,
            op.GetTopicPartitions(), AppData()->TypeRegistry, error))
    {
        return TRefusal{StatusInvalidParameter, error};
    }
    return result;
}

std::optional<TRefusal> CheckTopicOptions(const TPlanContext& c, const NKikimrSchemeOp::TCreateCdcStream& op, bool isAsyncReplication) {
    const auto invalid = [](const TString& reason) { return TRefusal{StatusInvalidParameter, reason}; };
    if (op.HasTopicPartitions() && op.GetTopicPartitions() <= 0) {
        return invalid("Topic partitions count must be greater than 0");
    }
    if (op.TopicPartitionBoundariesSize()) {
        if (!c.Tx.GetInternal() || isAsyncReplication) {
            return invalid("Explicit CDC topic boundaries require an internal request without async replication");
        }
        if (op.GetTopicAutoPartitioning() || op.GetStreamDescription().GetFormat() == NKikimrSchemeOp::ECdcStreamFormatProto) {
            return invalid("Explicit CDC topic boundaries require a static JSON topic");
        }
        if (op.GetTopicPartitions() != op.TopicPartitionBoundariesSize() + 1) {
            return invalid("CDC topic partition count must exceed the number of boundaries by one");
        }
    }
    const ui64 retention = op.GetRetentionPeriodSeconds();
    if (retention == 0 || retention > TSchemeShard::MaxPQLifetimeSeconds) {
        return invalid(TStringBuilder() << "Invalid retention period"
            << ": specified: " << retention << "s"
            << ", min: " << 1 << "s"
            << ", max: " << TSchemeShard::MaxPQLifetimeSeconds << "s");
    }
    return std::nullopt;
}

// Other parts.

TTxTransaction CreateStreamTx(NKikimrSchemeOp::EOperationType type, const TPath& workingDir, TTxId txId,
    const NKikimrSchemeOp::TCreateCdcStream& op, bool acceptExisted, bool initialScan, const TCdcStreamAccess& access)
{
    auto tx = TransactionTemplate(workingDir.PathString(), type);
    tx.SetInternal(access.Internal);
    if (access.ExpectedOwner) {
        access.ExpectedOwner->ToProto(tx.MutableExpectedReplicationOwnerPathId());
    }
    tx.SetFailOnExist(!acceptExisted);
    tx.MutableCreateCdcStream()->CopyFrom(op);
    if (initialScan) {
        tx.MutableLockGuard()->SetOwnerTxId(ui64(txId));
    }
    return tx;
}

void PlanCreateLock(TRequestPlan& plan, const TPath& workingDir, const TPath& table) {
    auto tx = TransactionTemplate(workingDir.PathString(), NKikimrSchemeOp::ESchemeOpCreateLock);
    tx.SetFailOnExist(false);
    tx.SetInternal(true);
    tx.MutableLockConfig()->SetName(table.LeafName());
    plan.Add(DECL_PART(CreateLock), tx);
}

void PlanDropLock(TRequestPlan& plan, const TPath& workingDir, const TPath& table, TTxId lock) {
    auto tx = TransactionTemplate(workingDir.PathString(), NKikimrSchemeOp::ESchemeOpDropLock);
    tx.SetFailOnExist(true);
    tx.SetInternal(true);
    tx.MutableLockConfig()->SetName(table.LeafName());
    tx.MutableLockGuard()->SetOwnerTxId(ui64(lock));
    plan.Add(DECL_PART(DropLock), tx);
}

// A user stream at the table of an index gives the index a new version.
void PlanTouchIndex(TRequestPlan& plan, const TPlanContext& c, const TPath& index) {
    auto tx = TransactionTemplate(index.Parent().PathString(), NKikimrSchemeOp::ESchemeOpAlterTableIndex);
    tx.MutableAlterTableIndex()->SetName(index.LeafName());
    tx.MutableAlterTableIndex()->SetState(NKikimrSchemeOp::EIndexStateReady);
    NCdcStreamAtTable::MaybeGuardIndexWithBaseCdcScanLock(tx, index, c.Operation);
    plan.Add(DECL_PART(CreateAlterTableIndex), tx);
}

std::optional<TRefusal> CheckTableForNewStream(const TPlanContext& c, const TPath& table, const TCdcStreamAccess& access) {
    const auto checks = table.Check();
    CheckStreamTableExists(checks);
    checks
        .NotUnderDeleting()
        .NotUnderOperation()
        .CanCreateCdcStream(access);
    CheckTablePathName(checks, table);
    if (!checks) {
        return TRefusal::From(checks);
    }
    if (table.IsInsideTableIndexPath()) {
        if (!NCdcStreamAtTable::IsIndexTypeSupportedForCdc(c.SS.Indexes.at(table->ParentPathId)->Type)) {
            return TRefusal{StatusPreconditionFailed, "Cannot add changefeed to index table"};
        }
        if (!AppData()->FeatureFlags.GetEnableChangefeedsOnIndexTables()) {
            return TRefusal{StatusPreconditionFailed, "Changefeed on index table is not supported yet"};
        }
    }
    return std::nullopt;
}

} // namespace

namespace NDecl {

TFoundStream FindNewStream(const TPlanContext& c, const TPath& workingDir, const TString& tableName, const TString& streamName,
    bool acceptExisted, const TCdcStreamAccess& access, bool isAsyncReplication)
{
    const auto table = workingDir.Child(tableName, TPath::TSplitChildTag{});
    if (auto refusal = CheckTableForNewStream(c, table, access)) {
        return *refusal;
    }
    if (isAsyncReplication) {
        for (const auto& [_, column] : c.SS.Tables.at(table->PathId)->Columns) {
            NKikimrSchemeOp::TDefaultExpressionColumnDescription expression;
            if (!column.IsDropped() && column.TryGetDefaultExpression(expression) && expression.GetWritable()) {
                return TRefusal{StatusPreconditionFailed, TStringBuilder()
                    << "Cannot create a replication changefeed on a table with DEFAULT expressions. Column: " << column.Name};
            }
        }
    }

    const auto stream = table.Child(streamName);
    const auto checks = stream.Check();
    CheckNewStreamPath(checks, stream, acceptExisted, c.Operation.UserToken.Get());
    if (!checks) {
        return TRefusal::From(checks);
    }
    return TStreamAtTable{table, stream};
}

TFoundStream FindStreamToAlter(const TPath& workingDir, const TString& tableName, const TString& streamName) {
    const auto table = workingDir.Child(tableName, TPath::TSplitChildTag{});
    if (const auto checks = table.Check(); CheckStreamTable(checks, table), !checks) {
        return TRefusal::From(checks);
    }
    const auto stream = table.Child(streamName);
    const auto checks = stream.Check();
    CheckStreamExists(checks);
    checks.NotUnderOperation();
    if (!checks) {
        return TRefusal::From(checks);
    }
    return TStreamAtTable{table, stream};
}

TFoundStream FindStreamToDrop(const TPath& workingDir, const TString& tableName, const TString& streamName) {
    const auto table = workingDir.Child(tableName);
    if (const auto checks = table.Check(); CheckStreamTable(checks, table), !checks.NotUnderOperation()) {
        return TRefusal::From(checks);
    }
    const auto stream = table.Child(streamName);
    const auto checks = stream.Check();
    CheckStreamExists(checks);
    checks
        .NotUnderDeleting()
        .NotUnderOperation();
    if (!checks) {
        return TRefusal::From(checks);
    }
    return TStreamAtTable{table, stream};
}

std::optional<TRefusal> CheckApplyIfAndLocks(const TPlanContext& c, const TPath& table) {
    TString error;
    if (!c.Raw()->CheckApplyIf(c.Tx, error)) {
        return TRefusal{StatusPreconditionFailed, error};
    }
    if (!c.SS.CheckLocks(table->PathId, c.Tx, error)) {
        return TRefusal{StatusMultipleModifications, error};
    }
    return std::nullopt;
}

TVector<TString> GetTableBoundaries(const TTableInfo& table) {
    const auto& partitions = table.GetPartitions();
    TVector<TString> result(Reserve(partitions.size()));
    for (size_t i = 0; i + 1 < partitions.size(); ++i) {
        result.push_back(partitions.at(i)->EndOfRange);
    }
    return result;
}

void PlanCreateStream(TRequestPlan& plan, TTxId txId, const NKikimrSchemeOp::TCreateCdcStream& op, const TPath& workingDir,
    const TPath& table, bool acceptExisted, bool initialScan, const TCdcStreamAccess& access)
{
    plan.Add(DECL_PART(CreateNewCdcStreamImpl),
        CreateStreamTx(NKikimrSchemeOp::ESchemeOpCreateCdcStreamImpl, table, txId, op, acceptExisted, initialScan, access));
    plan.Add(DECL_PART(CreateNewCdcStreamAtTable),
        CreateStreamTx(NKikimrSchemeOp::ESchemeOpCreateCdcStreamAtTable, workingDir, txId, op, acceptExisted, initialScan, access),
        initialScan);
}

void PlanStreamTopic(TRequestPlan& plan, const NKikimrSchemeOp::TCreateCdcStream& op, const TPath& stream,
    const TTableInfo& table, const TVector<TString>& boundaries, bool acceptExisted)
{
    const auto params = NCdc::MakeCdcPqPartParams(op, table.GetPartitions().size(),
        stream.DomainInfo()->GetSchemeLimits().MaxShardsInPath, AppData()->FeatureFlags);

    auto tx = TransactionTemplate(stream.PathString(), NKikimrSchemeOp::ESchemeOpCreatePersQueueGroup);
    tx.SetFailOnExist(!acceptExisted);

    auto& desc = *tx.MutableCreatePersQueueGroup();
    desc.SetName("streamImpl");
    desc.SetPartitionPerTablet(params.PartitionPerTablet);
    desc.SetTotalGroupCount(params.TotalGroupCount);

    auto& config = *desc.MutablePQTabletConfig();
    config.SetTopicName(stream.LeafName());
    config.SetTopicPath(stream.Child("streamImpl").PathString());
    config.SetMeteringMode(NKikimrPQ::TPQTabletConfig::METERING_MODE_REQUEST_UNITS);

    auto& partition = *config.MutablePartitionConfig();
    partition.SetLifetimeSeconds(op.GetRetentionPeriodSeconds());
    partition.SetWriteSpeedInBytesPerSecond(1_MB); // TODO: configurable write speed
    partition.SetBurstSize(1_MB); // TODO: configurable burst
    partition.SetMaxCountInPartition(Max<i32>());

    if (params.ReplicationAutoPartitioning || params.KeyRangeAutoPartitioning) {
        FillPartitionStrategy(config, params.MinPartitionCount, params.MaxPartitionCount);
    } else if (op.GetTopicAutoPartitioning()) {
        // The topic part refuses an explicit maximum below the minimum.
        const ui32 min = op.HasTopicPartitions() ? op.GetTopicPartitions() : 1;
        FillPartitionStrategy(config, min, op.HasMaxPartitionCount() ? op.GetMaxPartitionCount() : std::max<ui32>(min, 50));
    }
    if (params.KeyRangeAutoPartitioning) {
        config.SetSplitByPartitionKey(true);
    }
    if (!params.ReplicationAutoPartitioning && !op.GetTopicAutoPartitioning()) {
        FillKeyPartitions(desc, table, boundaries);
    }
    plan.Add(DECL_PART(CreateNewPQ), tx);
}

void PlanAlterStream(TRequestPlan& plan, const NKikimrSchemeOp::TAlterCdcStream& op, const TPath& workingDir, const TPath& table) {
    const auto make = [&](const TPath& dir, NKikimrSchemeOp::EOperationType type) {
        auto tx = TransactionTemplate(dir.PathString(), type);
        tx.MutableAlterCdcStream()->CopyFrom(op);
        if (op.HasGetReady()) {
            tx.MutableLockGuard()->SetOwnerTxId(op.GetGetReady().GetLockTxId());
        }
        return tx;
    };
    plan.Add(DECL_PART(CreateAlterCdcStreamImpl), make(table, NKikimrSchemeOp::ESchemeOpAlterCdcStreamImpl));
    plan.Add(DECL_PART(CreateAlterCdcStreamAtTable), make(workingDir, NKikimrSchemeOp::ESchemeOpAlterCdcStreamAtTable), op.HasGetReady());
}

void PlanRotateStream(TRequestPlan& plan, const NKikimrSchemeOp::TRotateCdcStream& op, const TPath& workingDir, const TPath& table) {
    const auto make = [&](const TPath& dir, NKikimrSchemeOp::EOperationType type) {
        auto tx = TransactionTemplate(dir.PathString(), type);
        tx.MutableRotateCdcStream()->CopyFrom(op);
        return tx;
    };
    plan.Add(DECL_PART(CreateRotateCdcStreamImpl), make(table, NKikimrSchemeOp::ESchemeOpRotateCdcStreamImpl));
    plan.Add(DECL_PART(CreateRotateCdcStreamAtTable), make(workingDir, NKikimrSchemeOp::ESchemeOpRotateCdcStreamAtTable));
}

void PlanDropStreams(TRequestPlan& plan, const TPlanContext& c, const NKikimrSchemeOp::TDropCdcStream& op, const TPath& workingDir,
    const TPath& table, const TVector<TPath>& streams, TTxId lock)
{
    const bool withLock = lock != InvalidTxId;
    const auto make = [&](const TPath& dir, NKikimrSchemeOp::EOperationType type) {
        auto tx = TransactionTemplate(dir.PathString(), type);
        if (withLock) {
            tx.MutableLockGuard()->SetOwnerTxId(ui64(lock));
        }
        return tx;
    };

    auto atTable = make(workingDir, NKikimrSchemeOp::ESchemeOpDropCdcStreamAtTable);
    atTable.MutableDropCdcStream()->CopyFrom(op);
    plan.Add(DECL_PART(CreateDropCdcStreamAtTable), atTable, withLock);

    if (withLock) {
        PlanDropLock(plan, workingDir, table, lock);
    }
    if (workingDir.IsTableIndex() && !AnyOf(streams, [](const TPath& s) { return IsContinuousBackupStream(s->Name); })) {
        PlanTouchIndex(plan, c, workingDir);
    }
    for (const auto& stream : streams) {
        auto tx = make(table, NKikimrSchemeOp::ESchemeOpDropCdcStreamImpl);
        tx.MutableDrop()->SetName(stream->Name);
        plan.Add(DECL_PART(CreateDropCdcStreamImpl), tx);
    }
    for (const auto& stream : streams) {
        for (const auto& [name, topicId] : stream->GetChildren()) {
            if (c.SS.PathsById.at(topicId)->Dropped()) {
                continue;
            }
            auto tx = TransactionTemplate(stream.PathString(), NKikimrSchemeOp::ESchemeOpDropPersQueueGroup);
            tx.MutableDrop()->SetName(name);
            plan.Add(DECL_PART(CreateDropPQ), tx);
        }
    }
}

} // namespace NDecl

namespace {

TPlanned PlanCreateCdcStream(const TPlanContext& c) {
    const auto& op = c.Tx.GetCreateCdcStream();
    const auto& desc = op.GetStreamDescription();
    const bool acceptExisted = !c.Tx.GetFailOnExist();
    const bool isAsyncReplication = AnyOf(desc.GetUserAttributes(), [](const auto& a) { return a.GetKey() == ATTR_ASYNC_REPLICATION; });
    const auto access = GetStreamAccess(c.Tx);

    if (!AppData()->PQConfig.GetTopicsAreFirstClassCitizen()) {
        return TRefusal{StatusPreconditionFailed, "CDC stream creation is not allowed when topic is not FirstClassCitizen"};
    }

    const auto workingDir = c.Resolve(c.Tx.GetWorkingDir());
    const auto found = FindNewStream(c, workingDir, op.GetTableName(), desc.GetName(), acceptExisted, access, isAsyncReplication);
    if (const auto* refusal = std::get_if<TRefusal>(&found)) {
        return *refusal;
    }
    const auto& [table, stream] = std::get<TStreamAtTable>(found);

    const ui64 streams = c.Raw()->GetAliveChildren(table.Base(), NKikimrSchemeOp::EPathTypeCdcStream) + 1;
    if (const ui64 limit = table.DomainInfo()->GetSchemeLimits().MaxTableCdcStreams; streams > limit) {
        return TRefusal{StatusResourceExhausted, TStringBuilder() << "cdc streams count has reached maximum value in the table"
            << ", children limit for dir in domain: " << limit
            << ", intention to create new children: " << streams};
    }
    if (!AppData()->PQConfig.GetEnableProtoSourceIdInfo()) {
        return TRefusal{StatusPreconditionFailed, "Changefeeds require proto source id info to be enabled"};
    }
    if (auto refusal = CheckApplyIfAndLocks(c, table)) {
        return *refusal;
    }

    // A stream with this name does not touch the index, and the index part is what checks the lock of the base table.
    const bool touchIndex = workingDir.IsTableIndex() && !IsContinuousBackupStream(desc.GetName());
    if (TString error; !touchIndex && !NCdcStreamAtTable::CheckIndexBaseLock(c.Tx, workingDir, c.Operation, error)) {
        return TRefusal{StatusMultipleModifications, error};
    }

    const bool initialScan = desc.GetState() == NKikimrSchemeOp::ECdcStreamStateScan;
    if (initialScan && !AppData()->FeatureFlags.GetEnableChangefeedInitialScan()) {
        return TRefusal{StatusPreconditionFailed, "Initial scan is not supported yet"};
    }
    if (auto refusal = CheckTopicOptions(c, op, isAsyncReplication)) {
        return *refusal;
    }
    const auto& info = *c.SS.Tables.at(table->PathId);
    const auto boundaries = ChooseBoundaries(info, op);
    if (const auto* refusal = std::get_if<TRefusal>(&boundaries)) {
        return *refusal;
    }

    TRequestPlan plan;
    if (initialScan) {
        PlanCreateLock(plan, workingDir, table);
    }
    if (touchIndex) {
        PlanTouchIndex(plan, c, workingDir);
    }
    PlanCreateStream(plan, c.Id.GetTxId(), op, workingDir, table, acceptExisted, initialScan, access);
    PlanStreamTopic(plan, op, stream, info, std::get<TVector<TString>>(boundaries), acceptExisted);
    return plan;
}

TPlanned PlanAlterCdcStream(const TPlanContext& c) {
    const auto& op = c.Tx.GetAlterCdcStream();
    const auto workingDir = c.Resolve(c.Tx.GetWorkingDir());
    const auto found = FindStreamToAlter(workingDir, op.GetTableName(), op.GetStreamName());
    if (const auto* refusal = std::get_if<TRefusal>(&found)) {
        return *refusal;
    }
    const auto& table = std::get<TStreamAtTable>(found).Table;
    if (auto refusal = CheckApplyIfAndLocks(c, table)) {
        return *refusal;
    }

    TRequestPlan plan;
    PlanAlterStream(plan, op, workingDir, table);
    if (op.HasGetReady()) {
        PlanDropLock(plan, workingDir, table, TTxId(op.GetGetReady().GetLockTxId()));
    }
    if (workingDir.IsTableIndex() && !IsContinuousBackupStream(op.GetStreamName())) {
        PlanTouchIndex(plan, c, workingDir);
    }
    return plan;
}

TPlanned PlanRotateCdcStream(const TPlanContext& c) {
    const auto& op = c.Tx.GetRotateCdcStream();
    if (op.GetTableName() != op.GetNewStream().GetTableName()) {
        return TRefusal{StatusInvalidParameter, "New stream should be created on the same table"};
    }

    const auto workingDir = c.Resolve(c.Tx.GetWorkingDir());
    const auto table = workingDir.Child(op.GetTableName());
    if (const auto checks = table.Check(); CheckStreamTable(checks, table), !checks) {
        return TRefusal::From(checks);
    }
    const auto oldStream = table.Child(op.GetOldStreamName());
    if (const auto checks = oldStream.Check(); CheckStreamExists(checks), !checks.NotUnderDeleting()) {
        return TRefusal::From(checks);
    }
    const auto newStream = table.Child(op.GetNewStream().GetStreamDescription().GetName());
    if (const auto checks = newStream.Check();
        CheckNewStreamPath(checks, newStream, !c.Tx.GetFailOnExist(), c.Operation.UserToken.Get()), !checks)
    {
        return TRefusal::From(checks);
    }
    if (auto refusal = CheckApplyIfAndLocks(c, table)) {
        return *refusal;
    }

    TRequestPlan plan;
    PlanRotateStream(plan, op, workingDir, table);
    return plan;
}

TPlanned PlanDropCdcStream(const TPlanContext& c) {
    const auto& op = c.Tx.GetDropCdcStream();
    if (op.GetStreamName().empty()) {
        return TRefusal{StatusInvalidParameter, "At least one StreamName must be specified"};
    }

    const auto workingDir = c.Resolve(c.Tx.GetWorkingDir());
    const auto table = workingDir.Child(op.GetTableName());
    TVector<TPath> streams;
    for (const auto& name : op.GetStreamName()) {
        const auto found = FindStreamToDrop(workingDir, op.GetTableName(), name);
        if (const auto* refusal = std::get_if<TRefusal>(&found)) {
            return *refusal;
        }
        streams.push_back(std::get<TStreamAtTable>(found).Stream);
    }

    TString error;
    if (!c.Raw()->CheckApplyIf(c.Tx, error)) {
        return TRefusal{StatusPreconditionFailed, error};
    }

    // An unfinished initial scan holds a lock of the table.
    TTxId lock = InvalidTxId;
    for (const auto& stream : streams) {
        const bool scan = c.SS.CdcStreams.at(stream->PathId)->State == TCdcStreamInfo::EState::ECdcStreamStateScan;
        const auto own = scan ? stream->CreateTxId : InvalidTxId;
        if (lock != InvalidTxId && lock != own) {
            return TRefusal{StatusPreconditionFailed, "Cannot drop CDC streams with different lock states in single operation"};
        }
        lock = own;
    }
    if (!c.SS.CheckLocks(table->PathId, lock, error)) {
        return TRefusal{StatusMultipleModifications, error};
    }

    TRequestPlan plan;
    PlanDropStreams(plan, c, op, workingDir, table, streams, lock);
    return plan;
}

} // namespace

DECL_PLANNER(CreateNewCdcStream, PlanCreateCdcStream)
DECL_PLANNER(CreateAlterCdcStream, PlanAlterCdcStream)
DECL_PLANNER(CreateRotateCdcStream, PlanRotateCdcStream)
DECL_PLANNER(CreateDropCdcStream, PlanDropCdcStream)

bool CreateDropCdcStream(TOperationId id, const TTxTransaction& tx, TOperationContext& context, TVector<ISubOperation::TPtr>& result) {
    return NDecl::BuildPartsInto(PlanDropCdcStream({*context.SS, id, tx, context.Ctx, context}), id, result);
}

// For planners of the old code.
namespace NCdc {

void DoCreateStreamImpl(TVector<ISubOperation::TPtr>& result, const NKikimrSchemeOp::TCreateCdcStream& op, const TOperationId& opId,
    const TPath& tablePath, const bool acceptExisted, const bool initialScan, const TCdcStreamAccess& access)
{
    result.push_back(CreateNewCdcStreamImpl(NextPartId(opId, result), CreateStreamTx(NKikimrSchemeOp::ESchemeOpCreateCdcStreamImpl,
        tablePath, opId.GetTxId(), op, acceptExisted, initialScan, access)));
}

void DoCreatePqPart(TVector<ISubOperation::TPtr>& result, const NKikimrSchemeOp::TCreateCdcStream& op, const TOperationId& opId,
    const TPath& streamPath, const TString&, TTableInfo::TCPtr table, const TVector<TString>& boundaries, const bool acceptExisted)
{
    TRequestPlan plan;
    PlanStreamTopic(plan, op, streamPath, *table, boundaries, acceptExisted);
    plan.BuildInto(result, opId);
}

} // namespace NCdc

} // namespace NKikimr::NSchemeShard
