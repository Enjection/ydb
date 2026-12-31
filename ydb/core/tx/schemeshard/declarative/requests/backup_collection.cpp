#include <ydb/core/tx/schemeshard/declarative/ops/backup_common.h>
#include <ydb/core/tx/schemeshard/declarative/plan.h>
#include <ydb/core/tx/schemeshard/schemeshard__op_traits.h>
#include <ydb/core/tx/schemeshard/schemeshard__operation_create_cdc_stream.h>
#include <ydb/core/tx/schemeshard/schemeshard_cdc_stream_common.h>

#include <ydb/core/backup/common/omit_backup.h>

namespace NKikimr::NSchemeShard {

namespace {

using namespace NDecl;
using enum NKikimrScheme::EStatus;

constexpr TStringBuf StreamSuffix = "_continuousBackupImpl";

struct TIndexTable {
    TString Key; // index/table
    TPath Path;
};

struct TSource {
    TString Path;
    TString InBackup;
    TPath Table;
    TVector<TIndexTable> IndexTables;
};

TString Now() {
    return NBackup::ToX509String(TlsActivationContext->AsActorContext().Now());
}

TVector<TIndexTable> FindIndexTables(const TPlanContext& c, const TPath& table) {
    TVector<TIndexTable> result;
    for (const auto& [name, id] : table.Base()->GetChildren()) {
        const TPath index = table.Child(name);
        if (!index->IsTableIndex() || index.IsDeleted() || !IsSupportedIndex(id, &c.SS)) {
            continue;
        }
        for (const auto& [implName, _] : index.Base()->GetChildren()) {
            if (const TPath impl = index.Child(implName); !impl.IsDeleted()) {
                result.push_back({name + "/" + implName, impl});
            }
        }
    }
    return result;
}

std::variant<TVector<TSource>, TRefusal> FindSources(const TPlanContext& c, const TPath& collection, bool increments, bool omitIndexes) {
    TVector<TSource> result;
    for (const auto& entry : c.SS.BackupCollections.at(collection->PathId)->Description.GetExplicitEntryList().GetEntries()) {
        const auto& path = entry.GetPath();
        const TPath table = c.Resolve(path);
        if (increments) {
            const auto checks = table.Check();
            checks
                .IsResolved()
                .NotDeleted()
                .IsTable();
            if (!checks) {
                return TRefusal::From(checks);
            }
        }
        const bool found = table.IsResolved() && !table.IsDeleted(); // if not, the copy part refuses
        if (found && NKikimr::NBackup::IsOmittedFromBackup(table->UserAttrs->Attrs)) {
            return TRefusal{StatusPreconditionFailed, TStringBuilder() << "Table " << path
                << " is marked with " << NKikimr::NBackup::OMIT_BACKUP_ATTRIBUTE << " and cannot be backed up"};
        }
        TString error;
        const auto inBackup = NBackup::PathInBackup(collection, path, error);
        if (!inBackup) {
            return TRefusal{StatusInvalidParameter, error};
        }
        result.push_back({path, inBackup, table, found && !omitIndexes ? FindIndexTables(c, table) : TVector<TIndexTable>()});
    }
    return result;
}

NKikimrSchemeOp::TCreateCdcStream BackupStream(const TString& table, const TString& name) {
    NKikimrSchemeOp::TCreateCdcStream op;
    op.SetTableName(table);
    auto& stream = *op.MutableStreamDescription();
    stream.SetName(name);
    stream.SetMode(NKikimrSchemeOp::ECdcStreamModeUpdate);
    stream.SetFormat(NKikimrSchemeOp::ECdcStreamFormatProto);
    return op;
}

// The stream of the backup before this one.
TString FindOldStream(const TPlanContext& c, const TPath& table) {
    TString result;
    for (const auto& [name, id] : table.Base()->GetChildren()) {
        const TPath child = table.Child(name);
        if (name.EndsWith(StreamSuffix) && !child.IsDeleted() && child.IsCdcStream()) {
            const auto* stream = c.SS.CdcStreams.FindPtr(id);
            if (stream && (*stream)->Format == NKikimrSchemeOp::ECdcStreamFormatProto) {
                result = name;
            }
        }
    }
    return result;
}

void PlanStream(TRequestPlan& plan, const TPath& table, const NKikimrSchemeOp::TCreateCdcStream& op) {
    plan.Append([=](auto& parts, TOperationId id) {
        NCdc::DoCreateStreamImpl(parts, op, id, table, false, false);
    });
}

// The topic of a stream has the partitions of the table.
void PlanTopic(TRequestPlan& plan, const TPlanContext& c, const TPath& table, const TString& stream) {
    const TTableInfo::TPtr info = c.SS.Tables.at(table->PathId);
    TVector<TString> boundaries;
    for (const auto* partition : info->GetPartitions()) {
        boundaries.push_back(partition->EndOfRange);
    }
    boundaries.pop_back();
    plan.Append([=](auto& parts, TOperationId id) {
        NCdc::DoCreatePqPart(parts, BackupStream(table.LeafName(), stream), id, table.Child(stream), stream, info, boundaries, false);
    });
}

TPlanned PlanBackup(const TPlanContext& c) {
    const auto& op = c.Tx.GetBackupBackupCollection();
    const TString path = JoinPath({c.Tx.GetWorkingDir(), op.GetName()});
    const TPath collection = c.Resolve(path);
    if (auto refusal = NBackup::CheckCollection(collection)) {
        return *refusal;
    }
    const auto& config = c.SS.BackupCollections.at(collection->PathId)->Description;
    if (config.GetExplicitEntryList().EntriesSize() == 0) {
        return TRefusal{StatusInvalidParameter, "backup collection has no tables"};
    }
    const bool increments = config.HasIncrementalBackupConfig();
    const bool omitIndexes = config.GetOmitIndexes() || config.GetIncrementalBackupConfig().GetOmitIndexes();
    const auto found = FindSources(c, collection, increments, omitIndexes);
    if (const auto* refusal = std::get_if<TRefusal>(&found)) {
        return *refusal;
    }
    const auto& sources = std::get<TVector<TSource>>(found);

    TRequestPlan plan;
    TTxTransaction control;
    control.SetOperationType(NKikimrSchemeOp::ESchemeOpCreateFullBackupOp);
    control.SetInternal(true);
    control.SetWorkingDir(collection.PathString());
    ui32 items = sources.size();
    for (const auto& source : sources) {
        items += source.IndexTables.size();
    }
    control.MutableCreateFullBackupOp()->SetExpectedItemCount(items); // for the progress only
    plan.Add(DECL_PART(CreateNewFullBackupOp), control);

    const TString stream = Now() + StreamSuffix;
    TTxTransaction copy;
    copy.SetOperationType(NKikimrSchemeOp::ESchemeOpCreateConsistentCopyTables);
    copy.SetInternal(true);
    for (const auto& source : sources) {
        auto& desc = *copy.MutableCreateConsistentCopyTables()->AddCopyTableDescriptions();
        desc.SetSrcPath(source.Path);
        desc.SetDstPath(JoinPath({path, op.GetTargetDir(), source.InBackup}));
        desc.SetOmitIndexes(omitIndexes);
        desc.SetOmitFollowers(true);
        desc.SetAllowUnderSameOperation(true);
        if (!increments) {
            continue;
        }

        if (TString error; !NCdcStreamAtTable::CheckIndexBaseLock(c.Tx, source.Table.Parent(), c.Operation, error)) {
            return TRefusal{StatusMultipleModifications, error};
        }
        // The copy part switches the table from the old stream to the new one.
        *desc.MutableCreateSrcCdcStream() = BackupStream(source.Table.LeafName(), stream);
        PlanStream(plan, source.Table, desc.GetCreateSrcCdcStream());
        if (const auto old = FindOldStream(c, source.Table)) {
            desc.MutableDropSrcCdcStream()->SetTableName(source.Path);
            desc.MutableDropSrcCdcStream()->AddStreamName(old);
        }
        for (const auto& [key, table] : source.IndexTables) {
            const auto create = BackupStream(table.LeafName(), stream);
            (*desc.MutableIndexImplTableCdcStreams())[key] = create;
            PlanStream(plan, table, create);
            if (const auto old = FindOldStream(c, table)) {
                auto& drop = (*desc.MutableIndexImplTableDropCdcStreams())[key];
                drop.SetTableName(table.LeafName());
                drop.AddStreamName(old);
            }
            // The scheme board must learn the new version of the table.
            c.Operation.SS->ClearDescribePathCaches(table.Base());
            c.Operation.OnComplete.PublishToSchemeBoard(c.Id, table->PathId);
        }
    }
    plan.TryAppend([copy, &context = c.Operation](auto& parts, TOperationId id) {
        return CreateConsistentCopyTables(id, copy, context, parts);
    });

    if (increments) {
        for (const auto& source : sources) {
            PlanTopic(plan, c, source.Table, stream);
        }
        for (const auto& source : sources) {
            for (const auto& index : source.IndexTables) {
                PlanTopic(plan, c, index.Path, stream);
            }
        }
    }
    return plan;
}

TPlanned PlanIncrementalBackup(const TPlanContext& c) {
    const auto& op = c.Tx.GetBackupIncrementalBackupCollection();
    const TPath collection = c.Resolve(JoinPath({c.Tx.GetWorkingDir(), op.GetName()}));
    if (auto refusal = NBackup::CheckCollection(collection)) {
        return *refusal;
    }
    const auto& config = c.SS.BackupCollections.at(collection->PathId)->Description;
    if (!config.HasIncrementalBackupConfig()) {
        return TRefusal{StatusInvalidParameter, "Incremental backup is disabled on this collection"};
    }
    const auto found = FindSources(c, collection, true, config.GetIncrementalBackupConfig().GetOmitIndexes());
    if (const auto* refusal = std::get_if<TRefusal>(&found)) {
        return *refusal;
    }
    const auto& sources = std::get<TVector<TSource>>(found);

    TVector<TTxTransaction> steps;
    const auto take = [&](const TString& table, const TString& backup) {
        auto& tx = steps.emplace_back();
        tx.SetWorkingDir(c.Tx.GetWorkingDir());
        tx.SetOperationType(NKikimrSchemeOp::ESchemeOpAlterContinuousBackup);
        tx.SetInternal(true);
        tx.MutableAlterContinuousBackup()->SetTableName(table);
        tx.MutableAlterContinuousBackup()->MutableTakeIncrementalBackup()->SetDstPath(
            JoinPath({op.GetName(), op.GetTargetDir(), backup}));
    };
    for (const auto& source : sources) {
        take(source.InBackup, source.InBackup);
    }
    for (const auto& source : sources) {
        for (const auto& index : source.IndexTables) {
            const auto name = JoinPath({source.InBackup, index.Key});
            take(name, JoinPath({"__ydb_backup_meta", "indexes", name}));
        }
    }

    TRequestPlan plan;
    plan.TryAppend([steps, collection, &context = c.Operation](auto& parts, TOperationId id) {
        TTxTransaction control;
        control.SetOperationType(NKikimrSchemeOp::ESchemeOpCreateLongIncrementalBackupOp);
        control.SetInternal(true);
        control.SetWorkingDir(collection.PathString());

        TIncrBackupQuota quota;
        for (const auto& tx : steps) {
            TPathId stream;
            if (!CreateAlterContinuousBackup(id, tx, context, parts, stream, quota)) {
                return false;
            }
            stream.ToProto(control.MutableCreateLongIncrementalBackupOp()->AddStreamPathIds());
        }
        if (!CheckIncrBackupQuota(id, collection, quota, context, parts)) {
            return false;
        }
        parts.push_back(CreateLongIncrementalBackupOp(NextPartId(id, parts), control));
        return true;
    });
    return plan;
}

} // namespace

namespace NOperation {

using TFullTag = TSchemeTxTraits<NKikimrSchemeOp::EOperationType::ESchemeOpBackupBackupCollection>;
using TIncrementalTag = TSchemeTxTraits<NKikimrSchemeOp::EOperationType::ESchemeOpBackupIncrementalBackupCollection>;

template <>
std::optional<THashMap<TString, THashSet<TString>>> GetRequiredPaths<TFullTag>(TFullTag, const TTxTransaction& tx, const TOperationContext& context) {
    const auto& op = tx.GetBackupBackupCollection();
    return NBackup::GetBackupRequiredPaths(tx, op.GetTargetDir(), op.GetName(), context);
}

template <>
bool Rewrite(TFullTag, TTxTransaction& tx) {
    tx.MutableBackupBackupCollection()->SetTargetDir(NBackup::FullBackupDirName(Now()));
    return true;
}

template <>
std::optional<THashMap<TString, THashSet<TString>>> GetRequiredPaths<TIncrementalTag>(TIncrementalTag, const TTxTransaction& tx, const TOperationContext& context) {
    const auto& op = tx.GetBackupIncrementalBackupCollection();
    return NBackup::GetBackupRequiredPaths(tx, op.GetTargetDir(), op.GetName(), context);
}

template <>
bool Rewrite(TIncrementalTag, TTxTransaction& tx) {
    tx.MutableBackupIncrementalBackupCollection()->SetTargetDir(NBackup::IncrementalBackupDirName(Now()));
    return true;
}

} // namespace NOperation

DECL_PLANNER(CreateBackupBackupCollection, PlanBackup)
DECL_PLANNER(CreateBackupIncrementalBackupCollection, PlanIncrementalBackup)

} // namespace NKikimr::NSchemeShard
