#include "cdc_stream.h"

#include <ydb/core/tx/schemeshard/declarative/ops/cdc_stream.h>
#include <ydb/core/tx/schemeshard/schemeshard__backup_collection_common.h>
#include <ydb/core/tx/schemeshard/schemeshard__operation_create_cdc_stream.h>

#include <ydb/core/base/appdata.h>

namespace NKikimr::NSchemeShard {

namespace {

using namespace NDecl;
using enum NKikimrScheme::EStatus;

TString NewBackupStreamName(const TPlanContext& c) {
    return NBackup::ToX509String(c.Ctx.Now()) + "_continuousBackupImpl";
}

NKikimrSchemeOp::TCreateCdcStream BackupStream(const TString& table, const TString& name) {
    NKikimrSchemeOp::TCreateCdcStream op;
    op.SetTableName(table);
    auto& desc = *op.MutableStreamDescription();
    desc.SetName(name);
    desc.SetMode(NKikimrSchemeOp::ECdcStreamModeUpdate);
    desc.SetFormat(NKikimrSchemeOp::ECdcStreamFormatProto);
    return op;
}

TPlanned PlanCreateContinuousBackup(const TPlanContext& c) {
    const auto& op = c.Tx.GetCreateContinuousBackup();
    const auto& desc = op.GetContinuousBackupDescription();
    const auto name = desc.HasStreamName() ? desc.GetStreamName() : NewBackupStreamName(c);
    const bool acceptExisted = !c.Tx.GetFailOnExist();

    const auto workingDir = c.Resolve(c.Tx.GetWorkingDir());
    const auto found = FindNewStream(c, workingDir, op.GetTableName(), name, acceptExisted);
    if (const auto* refusal = std::get_if<TRefusal>(&found)) {
        return *refusal;
    }
    const auto& [table, stream] = std::get<TStreamAtTable>(found);
    if (auto refusal = CheckApplyIfAndLocks(c, table)) {
        return *refusal;
    }
    if (TString error; !NCdcStreamAtTable::CheckIndexBaseLock(c.Tx, workingDir, c.Operation, error)) {
        return TRefusal{StatusMultipleModifications, error};
    }

    const auto& info = *c.SS.Tables.at(table->PathId);
    const auto streamOp = BackupStream(op.GetTableName(), name);
    TRequestPlan plan;
    PlanCreateStream(plan, c.Id.GetTxId(), streamOp, workingDir, table, acceptExisted, false);
    PlanStreamTopic(plan, streamOp, stream, info, GetTableBoundaries(info), acceptExisted);
    return plan;
}

TPlanned PlanDropContinuousBackup(const TPlanContext& c) {
    const auto& tableName = c.Tx.GetDropContinuousBackup().GetTableName();
    const auto workingDir = c.Resolve(c.Tx.GetWorkingDir());
    const auto table = workingDir.Child(tableName);
    if (const auto checks = table.Check(); CheckStreamTable(checks, table), !checks.NotUnderOperation()) {
        return TRefusal::From(checks);
    }

    NKikimrSchemeOp::TDropCdcStream op;
    op.SetTableName(tableName);
    TVector<TPath> streams;
    for (const auto& [name, _] : table->GetChildren()) {
        if (!IsContinuousBackupStream(name)) {
            continue;
        }
        const auto found = FindStreamToDrop(workingDir, tableName, name);
        if (const auto* refusal = std::get_if<TRefusal>(&found)) {
            return *refusal;
        }
        op.AddStreamName(name);
        streams.push_back(std::get<TStreamAtTable>(found).Stream);
    }
    if (streams.empty()) {
        return TRefusal{StatusPathDoesNotExist, TStringBuilder() << "Table has no continuous backup: " << table.PathString()};
    }

    TString error;
    if (!c.Raw()->CheckApplyIf(c.Tx, error)) {
        return TRefusal{StatusPreconditionFailed, error};
    }
    if (!c.SS.CheckLocks(table->PathId, InvalidTxId, error)) {
        return TRefusal{StatusMultipleModifications, error};
    }

    TRequestPlan plan;
    PlanDropStreams(plan, c, op, workingDir, table, streams);
    return plan;
}

// Alter: stop, or take an increment.

// Names begin with the time, and children are sorted by name.
TString FindLastBackupStream(const TSchemeShard& ss, const TPath& table) {
    TString last;
    for (const auto& [name, id] : table->GetChildren()) {
        if (IsContinuousBackupStream(name) && ss.PathsById.at(id)->IsCdcStream() && !ss.PathsById.at(id)->Dropped()
            && ss.CdcStreams.at(id)->Format == NKikimrSchemeOp::ECdcStreamFormatProto)
        {
            last = name;
        }
    }
    return last;
}

void PlanBackupTable(TRequestPlan& plan, const TPath& dst, const NKikimrSchemeOp::TTableDescription& source) {
    auto tx = TransactionTemplate(dst.Parent().PathString(), NKikimrSchemeOp::ESchemeOpCreateTable);
    tx.SetAllowAccessToPrivatePaths(true);

    auto& attrs = *tx.MutableAlterUserAttributes();
    attrs.SetPathName(dst.LeafName());
    auto& attr = *attrs.AddUserAttributes();
    attr.SetKey(TString(ATTR_INCREMENTAL_BACKUP));
    attr.SetValue("{}");

    auto& desc = *tx.MutableCreateTable();
    desc.CopyFrom(source);
    desc.SetName(dst.LeafName());
    desc.SetSystemColumnNamesAllowed(true);

    auto& replication = *desc.MutableReplicationConfig();
    replication.SetMode(NKikimrSchemeOp::TTableReplicationConfig::REPLICATION_MODE_READ_ONLY);
    replication.SetConsistencyLevel(NKikimrSchemeOp::TTableReplicationConfig::CONSISTENCY_LEVEL_ROW);

    // Tells the DataShard that this is not an async replica.
    auto& backup = *desc.MutableIncrementalBackupConfig();
    backup.SetMode(NKikimrSchemeOp::TTableIncrementalBackupConfig::RESTORE_MODE_INCREMENTAL_BACKUP);
    backup.SetConsistency(NKikimrSchemeOp::TTableIncrementalBackupConfig::CONSISTENCY_WEAK);

    for (auto& column : *desc.MutableColumns()) {
        column.SetNotNull(false);
        if (column.HasDefaultFromSequence()) {
            column.ClearDefaultFromSequence();
        }
    }
    auto& metadata = *desc.AddColumns();
    metadata.SetName("__ydb_incrBackupImpl_changeMetadata");
    metadata.SetType("String");
    metadata.SetNotNull(false);
    // TODO: cleanup all sequences

    plan.Add(DECL_PART(CreateNewTable), tx, THashSet<TString>(), /* allowPgForBackup */ true);
}

// The topic of the old stream writes its changes to the backup table.
void PlanOffload(TRequestPlan& plan, const TPlanContext& c, const TPath& topic, const TPath& dst) {
    auto tx = TransactionTemplate(topic.PathString(), NKikimrSchemeOp::ESchemeOpAlterPersQueueGroup);
    tx.SetAllowAccessToPrivatePaths(true);

    auto& desc = *tx.MutableAlterPersQueueGroup();
    desc.SetPathId(topic->PathId.LocalPathId);

    auto& config = *desc.MutablePQTabletConfig();
    if (const auto& stored = c.SS.Topics.at(topic->PathId)->TabletConfig) {
        Y_ABORT_UNLESS(ParseFromStringNoSizeLimit(config, stored), "Previously serialized pq tablet config cannot be parsed");
    }
    config.ClearPartitionKeySchema();
    auto& backup = *config.MutableOffloadConfig()->MutableIncrementalBackup();
    backup.SetDstPath(dst.PathString());
    backup.SetTxId(ui64(c.Id.GetTxId()));

    plan.Add(DECL_PART(CreateAlterPQ), tx);
}

std::optional<TRefusal> PlanIncrement(TRequestPlan& plan, TIncrBackupQuota& quota, const TPlanContext& c,
    const TPath& workingDir, const TPath& table, const TPath& oldStream)
{
    const auto& op = c.Tx.GetAlterContinuousBackup();
    const auto& take = op.GetTakeIncrementalBackup();
    const auto& info = *c.SS.Tables.at(table->PathId);

    const auto backupTable = workingDir.Child(take.GetDstPath(), TPath::TSplitChildTag{});
    if (backupTable.GetPathIdForDomain() != table.GetPathIdForDomain()) { // parts would need different coordinators
        return TRefusal{StatusInvalidParameter, TStringBuilder()
            << "Incremental backup table must be in the same database as the source table"
            << ", table: " << table.PathString()
            << ", backup table: " << backupTable.PathString()};
    }

    const auto name = take.HasDstStreamPath() ? take.GetDstStreamPath() : NewBackupStreamName(c);
    const auto found = FindNewStream(c, workingDir, op.GetTableName(), name, false);
    if (const auto* refusal = std::get_if<TRefusal>(&found)) {
        return *refusal;
    }
    const auto& newStream = std::get<TStreamAtTable>(found).Stream;
    const auto newTopic = newStream.Child("streamImpl");

    // The part of the backup table writes at once, so no later part may be refused.
    for (const auto& path : {backupTable, newTopic}) {
        if (const auto checks = path.Check(); !checks.DepthLimit()) {
            return TRefusal::From(checks);
        }
    }
    NKikimrSchemeOp::TTableDescription schema;
    c.Raw()->DescribeTable(info, AppData(c.Ctx)->TypeRegistry, true, &schema);
    const ui64 columns = schema.ColumnsSize() + 1; // and the change metadata
    if (const ui64 limit = backupTable.DomainInfo()->GetSchemeLimits().MaxTableColumns; columns > limit) {
        return TRefusal{StatusSchemeError, TStringBuilder()
            << "Too many columns for incremental backup table"
            << ", table: " << table.PathString()
            << ", columns: " << columns
            << ", limit: " << limit};
    }

    const auto streamOp = BackupStream(op.GetTableName(), name);
    NKikimrSchemeOp::TRotateCdcStream rotate;
    rotate.SetTableName(op.GetTableName());
    rotate.SetOldStreamName(oldStream->Name);
    rotate.MutableNewStream()->CopyFrom(streamOp);

    PlanRotateStream(plan, rotate, workingDir, table);
    PlanBackupTable(plan, backupTable, schema);
    PlanOffload(plan, c, oldStream.Child("streamImpl"), backupTable);
    PlanStreamTopic(plan, streamOp, newStream, info, GetTableBoundaries(info), false);

    const auto topicParams = NCdc::MakeCdcPqPartParams(streamOp, info.GetPartitions().size(),
        newStream.DomainInfo()->GetSchemeLimits().MaxShardsInPath, AppData()->FeatureFlags);
    quota.Add(newStream, 0, 0);
    quota.Add(backupTable, TTableInfo::ShardsToCreate(schema), 0);
    quota.Add(newTopic, topicParams.ShardsToCreate(), topicParams.TotalGroupCount);
    return std::nullopt;
}

TPlanned PlanAlterContinuousBackup(const TPlanContext& c, TPathId& outStream, TIncrBackupQuota& quota) {
    const auto& op = c.Tx.GetAlterContinuousBackup();
    const auto workingDir = c.Resolve(c.Tx.GetWorkingDir());
    const auto tablePath = workingDir.Child(op.GetTableName(), TPath::TSplitChildTag{});
    if (const auto checks = tablePath.Check(); !checks.NotEmpty().IsResolved()) {
        return TRefusal::From(checks);
    }

    const auto name = FindLastBackupStream(c.SS, tablePath);
    if (!name) {
        return TRefusal{StatusInvalidParameter, "Last continuous backup stream is not found"};
    }
    const auto found = FindStreamToAlter(workingDir, op.GetTableName(), name);
    if (const auto* refusal = std::get_if<TRefusal>(&found)) {
        return *refusal;
    }
    const auto& [table, stream] = std::get<TStreamAtTable>(found);
    if (auto refusal = CheckApplyIfAndLocks(c, table)) {
        return *refusal;
    }
    outStream = stream->PathId;

    TRequestPlan plan;
    switch (op.GetActionCase()) {
    case NKikimrSchemeOp::TAlterContinuousBackup::kStop: {
        NKikimrSchemeOp::TAlterCdcStream alter;
        alter.SetTableName(op.GetTableName());
        alter.SetStreamName(name);
        alter.MutableDisable();
        PlanAlterStream(plan, alter, workingDir, table);
        return plan;
    }
    case NKikimrSchemeOp::TAlterContinuousBackup::kTakeIncrementalBackup:
        if (auto refusal = PlanIncrement(plan, quota, c, workingDir, table, stream)) {
            return *refusal;
        }
        return plan;
    default:
        return TRefusal{StatusInvalidParameter, TStringBuilder() << "Unknown action: " << static_cast<ui32>(op.GetActionCase())};
    }
}

// The part of the backup table writes at once, so a limit that a later part hits could not be undone.
std::optional<TRefusal> CheckQuota(TSchemeShard* ss, const TPath& path, const TIncrBackupQuota& quota) {
    const auto checks = path.Check();
    checks
        .PathsLimit(quota.Paths)
        .ShardsLimit(quota.Shards)
        .PQPartitionsLimit(quota.PqPartitions);
    if (!checks) {
        return TRefusal::From(checks);
    }

    // New paths have no shards yet, so the largest one decides.
    const auto& limits = path.DomainInfo()->GetSchemeLimits();
    if (quota.MaxPathShards > limits.MaxShardsInPath) {
        return TRefusal{StatusResourceExhausted, TStringBuilder()
            << "shards count limit exceeded (in dir)"
            << ", limit: " << limits.MaxShardsInPath
            << ", delta: " << quota.MaxPathShards};
    }

    // Tables of a collection share directories, which other parts have created already.
    for (const auto& [parent, delta] : quota.NewChildren) {
        const auto dir = TPath::Resolve(parent, ss);
        const ui64 children = dir.IsResolved() && !dir.IsDeleted() ? dir->GetAliveChildren() - dir->GetBackupChildren() : 0;
        if (children + delta > limits.MaxChildrenInDir) {
            return TRefusal{StatusResourceExhausted, TStringBuilder()
                << "children count limit exceeded"
                << ", path: " << parent
                << ", limit: " << limits.MaxChildrenInDir
                << ", children: " << children
                << ", delta: " << delta};
        }
    }
    return std::nullopt;
}

TPlanned PlanAlterOneBackup(const TPlanContext& c) {
    TPathId stream;
    TIncrBackupQuota quota;
    auto planned = PlanAlterContinuousBackup(c, stream, quota);
    if (std::holds_alternative<TRefusal>(planned)) {
        return planned;
    }
    const auto table = c.Resolve(c.Tx.GetWorkingDir()).Child(c.Tx.GetAlterContinuousBackup().GetTableName(), TPath::TSplitChildTag{});
    if (auto refusal = CheckQuota(c.Raw(), table, quota)) {
        return *refusal;
    }
    return planned;
}

} // namespace

DECL_PLANNER(CreateNewContinuousBackup, PlanCreateContinuousBackup)
DECL_PLANNER(CreateAlterContinuousBackup, PlanAlterOneBackup)
DECL_PLANNER(CreateDropContinuousBackup, PlanDropContinuousBackup)

bool CreateAlterContinuousBackup(TOperationId id, const TTxTransaction& tx, TOperationContext& context, TVector<ISubOperation::TPtr>& result) {
    return BuildPartsInto(PlanAlterOneBackup({*context.SS, id, tx, context.Ctx, context}), id, result);
}

bool CreateAlterContinuousBackup(TOperationId id, const TTxTransaction& tx, TOperationContext& context, TVector<ISubOperation::TPtr>& result,
    TPathId& outStream, TIncrBackupQuota& quota)
{
    return BuildPartsInto(PlanAlterContinuousBackup({*context.SS, id, tx, context.Ctx, context}, outStream, quota), id, result);
}

void TIncrBackupQuota::Add(const TPath& path, ui64 shards, ui64 pqPartitions) {
    ++Paths;
    ++NewChildren[path.Parent().PathString()];
    Shards += shards;
    PqPartitions += pqPartitions;
    MaxPathShards = Max(MaxPathShards, shards);
}

bool CheckIncrBackupQuota(TOperationId id, const TPath& path, const TIncrBackupQuota& quota, TOperationContext& context, TVector<ISubOperation::TPtr>& result) {
    if (auto refusal = CheckQuota(context.SS, path, quota)) {
        result = {CreateReject(id, refusal->Status, refusal->Reason)};
        return false;
    }
    return true;
}

} // namespace NKikimr::NSchemeShard
