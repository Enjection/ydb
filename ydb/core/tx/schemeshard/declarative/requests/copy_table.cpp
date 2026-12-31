#include <ydb/core/tx/schemeshard/declarative/ops/copy_move.h>
#include <ydb/core/tx/schemeshard/declarative/plan.h>

#include <util/generic/algorithm.h>
#include <util/generic/overloaded.h>

namespace NKikimr::NSchemeShard {

namespace {

using namespace NDecl;
using enum NKikimrScheme::EStatus;

// Nothing for an index that cannot be copied.
std::optional<TTxTransaction> CopyIndexTask(const TTableIndexInfo& index, const TString& table, const TString& name, const TTxTransaction& request) {
    if (index.Type == NKikimrSchemeOp::EIndexTypeInvalid || (index.Type == NKikimrSchemeOp::EIndexTypeGlobalHnsw
            && !std::holds_alternative<NKikimrSchemeOp::THnswIndexDescription>(index.SpecializedIndexDescription)))
    {
        return std::nullopt;
    }

    auto tx = TransactionTemplate(table, NKikimrSchemeOp::ESchemeOpCreateTableIndex);
    tx.SetFailOnExist(request.GetFailOnExist());
    tx.SetInternal(request.GetInternal());
    auto& copy = *tx.MutableCreateTableIndex();
    copy.SetName(name);
    copy.SetType(index.Type);
    copy.SetState(index.State);
    copy.MutableKeyColumnNames()->Assign(index.IndexKeys.begin(), index.IndexKeys.end());
    copy.MutableDataColumnNames()->Assign(index.IndexDataColumns.begin(), index.IndexDataColumns.end());
    std::visit(TOverloaded{
        [](const std::monostate&) {},
        [&](const NKikimrSchemeOp::TVectorIndexKmeansTreeDescription& d) { *copy.MutableVectorIndexKmeansTreeDescription() = d; },
        [&](const NKikimrSchemeOp::THnswIndexDescription& d) { *copy.MutableHnswIndexDescription() = d; },
        [&](const NKikimrSchemeOp::TFulltextIndexDescription& d) { *copy.MutableFulltextIndexDescription() = d; },
        [&](const NKikimrSchemeOp::TBloomFilter& d) { *copy.MutableBloomFilterDescription() = d; },
        [&](const NKikimrSchemeOp::TBloomNGrammFilter& d) { *copy.MutableBloomNGrammFilterDescription() = d; },
    }, index.SpecializedIndexDescription);
    return tx;
}

void PlanSequences(TRequestPlan& plan, const TSchemeShard& ss, const TPath& table, const TString& dstTable, bool failOnExist) {
    for (const auto& [name, id] : table.Base()->GetChildren()) {
        const auto child = table.Child(name);
        if (!child.IsSequence() || child.IsDeleted()) {
            continue;
        }
        auto tx = TransactionTemplate(dstTable, NKikimrSchemeOp::ESchemeOpCreateSequence);
        tx.SetFailOnExist(failOnExist);
        tx.MutableCopySequence()->SetCopyFrom(child.PathString());
        *tx.MutableSequence() = ss.Sequences.at(id)->Description;
        plan.Add(DECL_PART(CreateCopySequence), tx);
    }
}

struct TCopiedIndexes {
    TTxTransaction Request; // FailOnExist and Internal for the indexes
    bool OmitTables = false;
    std::function<TTxTransaction(TPath src, TPath dst, const TString& key)> TableTask;
    std::function<TString(const TTableIndexInfo&)> Refusal;
};

std::optional<TRefusal> PlanIndexes(TRequestPlan& plan, const TPlanContext& c, const TPath& src, const TPath& dst, const TCopiedIndexes& how) {
    for (const auto& [name, id] : src.Base()->GetChildren()) {
        const auto srcIndex = src.Child(name);
        if (srcIndex.IsDeleted() || !srcIndex.IsTableIndex()) {
            continue;
        }
        const auto& index = *c.SS.Indexes.at(id);
        if (index.State != NKikimrSchemeOp::EIndexStateReady) {
            continue;
        }
        const auto task = CopyIndexTask(index, dst.PathString(), name, how.Request);
        if (!task) {
            return TRefusal{StatusInvalidParameter, how.Refusal(index)};
        }
        const bool local = TTableIndexInfo::IsLocalIndex(index.Type);
        if (local && src->IsColumnTable()) {
            plan.Add(DECL_PART(CreateNewColumnTableLocalIndex), *task);
        } else {
            plan.Add(DECL_PART(CreateNewTableIndex), *task);
        }
        if (local || how.OmitTables) {
            continue;
        }

        const auto dstIndex = dst.Child(name);
        for (const auto& [implName, _] : srcIndex.Base()->GetChildren()) {
            const auto srcImpl = srcIndex.Child(implName);
            if (srcImpl.IsDeleted()) {
                continue;
            }
            const auto dstImpl = dstIndex.Child(implName);
            plan.Add(DECL_PART(CreateCopyTable), how.TableTask(srcImpl, dstImpl, TStringBuilder() << name << '/' << implName));
            PlanSequences(plan, c.SS, srcImpl, dstImpl.PathString(), c.Tx.GetFailOnExist());
        }
    }
    return std::nullopt;
}

// Fields of a copy that both requests have.
template <class TCopy>
TTxTransaction CopyTableTask(const TPath& src, const TPath& dst, const TCopy& copy, bool failOnExist) {
    auto tx = TransactionTemplate(dst.Parent().PathString(), NKikimrSchemeOp::ESchemeOpCreateTable);
    tx.SetFailOnExist(failOnExist);
    auto& table = *tx.MutableCreateTable();
    table.SetName(dst.LeafName());
    table.SetCopyFromTable(src.PathString());
    table.SetOmitFollowers(copy.GetOmitFollowers());
    table.SetIsBackup(copy.GetIsBackup());
    return tx;
}

// One table with its indexes.
TPlanned PlanCopyTable(const TPlanContext& c) {
    const auto& request = c.Tx.GetCreateTable();
    const auto src = c.Resolve(request.GetCopyFromTable());
    {
        const auto checks = src.Check();
        checks
            .NotEmpty()
            .NotUnderDomainUpgrade()
            .IsAtLocalSchemeShard()
            .IsResolved()
            .NotDeleted()
            .NotUnderDeleting()
            .IsTable()
            .NotBackupTable();
        if (checks && !src.ShouldSkipCommonPathCheckForIndexImplTable()) {
            checks.IsCommonSensePath();
        }
        if (!request.GetAllowUnderSameOperation()) {
            checks.NotUnderOperation();
        }
        if (!checks) {
            return TRefusal::From(checks);
        }
    }

    TRequestPlan plan;
    const auto dst = c.Resolve(c.Tx.GetWorkingDir()).Child(request.GetName());
    const bool failOnExist = c.Tx.GetFailOnExist();

    auto table = TransactionTemplate(c.Tx.GetWorkingDir(), NKikimrSchemeOp::ESchemeOpCreateTable);
    table.SetFailOnExist(failOnExist);
    auto& copy = *table.MutableCreateTable();
    copy.SetName(request.GetName());
    copy.SetCopyFromTable(request.GetCopyFromTable());
    copy.SetOmitFollowers(request.GetOmitFollowers());
    copy.SetIsBackup(request.GetIsBackup());
    *copy.MutablePartitionConfig() = request.GetPartitionConfig();
    if (c.Tx.HasCreateCdcStream()) {
        *table.MutableCreateCdcStream() = c.Tx.GetCreateCdcStream();
    }
    if (request.HasDropSrcCdcStream()) {
        *copy.MutableDropSrcCdcStream() = request.GetDropSrcCdcStream();
    }
    plan.Add(DECL_PART(CreateCopyTable), table);

    TCopiedIndexes how{
        .OmitTables = request.GetOmitIndexes(),
        .TableTask = [&](TPath srcImpl, TPath dstImpl, const TString&) { return CopyTableTask(srcImpl, dstImpl, request, failOnExist); },
        .Refusal = [](const TTableIndexInfo& index) {
            return index.Type == NKikimrSchemeOp::EIndexTypeGlobalHnsw
                ? TString("HNSW index type and description do not match")
                : InvalidIndexType(index.Type);
        },
    };
    how.Request.SetFailOnExist(failOnExist);
    if (auto refusal = PlanIndexes(plan, c, src, dst, how)) {
        return *refusal;
    }
    PlanSequences(plan, c.SS, src, dst.PathString(), failOnExist);
    return plan;
}

// Many tables at one step: a backup, an export, an incremental backup.

std::optional<TRefusal> PlanOneOfMany(TRequestPlan& plan, const TPlanContext& c, const TPath& first, const NKikimrSchemeOp::TCopyTableConfig& request) {
    const auto src = c.Resolve(request.GetSrcPath());
    {
        const auto checks = src.Check();
        checks
            .IsResolved()
            .NotDeleted()
            .NotUnderDeleting()
            .Or(&TPath::TChecker::IsColumnTable, &TPath::TChecker::IsTable)
            .NotBackupTable();
        if (!src.ShouldSkipCommonPathCheckForIndexImplTable()) {
            checks.IsCommonSensePath();
        }
        checks.IsTheSameDomain(first);
        if (!request.GetAllowUnderSameOperation()) {
            checks.NotUnderOperation();
        }
        if (!checks) {
            return TRefusal::From(checks);
        }
    }

    const auto dst = c.Resolve(request.GetDstPath());
    if (src->IsTable()) {
        auto table = CopyTableTask(src, dst, request, true);
        auto& copy = *table.MutableCreateTable();
        copy.SetAllowUnderSameOperation(request.GetAllowUnderSameOperation());
        if (request.HasCreateSrcCdcStream()) {
            *table.MutableCreateCdcStream() = request.GetCreateSrcCdcStream();
        }
        if (request.HasDropSrcCdcStream()) {
            *copy.MutableDropSrcCdcStream() = request.GetDropSrcCdcStream();
        }
        if (request.HasTargetPathTargetState()) {
            copy.SetPathState(request.GetTargetPathTargetState());
        }
        plan.Add(DECL_PART(CreateCopyTable), table);
    } else {
        auto table = TransactionTemplate(dst.Parent().PathString(), NKikimrSchemeOp::ESchemeOpCreateColumnTable);
        table.SetFailOnExist(true);
        auto& copy = *table.MutableCreateColumnTable();
        copy.SetName(dst.LeafName());
        copy.SetCopyFromTable(src.PathString());
        copy.SetIsBackup(request.GetIsBackup());
        plan.Add(DECL_PART(CreateReadOnlyCopyColumnTable), table);
    }

    if (!request.GetOmitIndexes()) {
        TCopiedIndexes how{
            .TableTask = [&](TPath srcImpl, TPath dstImpl, const TString& key) {
                auto table = CopyTableTask(srcImpl, dstImpl, request, true);
                table.MutableCreateTable()->SetAllowUnderSameOperation(request.GetAllowUnderSameOperation());
                if (const auto it = request.GetIndexImplTableCdcStreams().find(key); it != request.GetIndexImplTableCdcStreams().end()) {
                    *table.MutableCreateCdcStream() = it->second;
                }
                if (const auto it = request.GetIndexImplTableDropCdcStreams().find(key); it != request.GetIndexImplTableDropCdcStreams().end()) {
                    *table.MutableCreateTable()->MutableDropSrcCdcStream() = it->second;
                }
                return table;
            },
            .Refusal = [](const TTableIndexInfo& index) {
                return TStringBuilder() << "Consistent copy table doesn't support table with index type " << index.Type;
            },
        };
        how.Request.SetFailOnExist(true);
        how.Request.SetInternal(c.Tx.GetInternal());
        if (auto refusal = PlanIndexes(plan, c, src, dst, how)) {
            return refusal;
        }
    }
    PlanSequences(plan, c.SS, src, dst.PathString(), c.Tx.GetFailOnExist());
    return std::nullopt;
}

TPlanned PlanConsistentCopy(const TPlanContext& c) {
    const auto& request = c.Tx.GetCreateConsistentCopyTables();
    const auto& tables = request.GetCopyTableDescriptions();
    if (tables.empty()) {
        return TRefusal{StatusInvalidParameter, "no task to do, empty list CopyTableDescriptions"};
    }

    const auto first = c.Resolve(tables[0].GetSrcPath());
    {
        const auto checks = first.Check();
        checks
            .NotEmpty()
            .NotUnderDomainUpgrade()
            .IsAtLocalSchemeShard();
        if (!checks) {
            return TRefusal::From(checks);
        }
    }

    const auto& limits = first.DomainInfo()->GetSchemeLimits();
    const auto limit = AllOf(tables, [](const auto& one) { return one.GetIsBackup(); })
        ? Max(limits.MaxObjectsInBackup, limits.MaxConsistentCopyTargets)
        : limits.MaxConsistentCopyTargets;
    if (request.CopyTableDescriptionsSize() > limit) {
        return TRefusal{StatusInvalidParameter, TStringBuilder()
            << "Consistent copy object count limit exceeded"
            << ", limit: " << limit
            << ", objects: " << request.CopyTableDescriptionsSize()};
    }
    if (TString error; !c.Raw()->CheckApplyIf(c.Tx, error)) {
        return TRefusal{StatusPreconditionFailed, error};
    }

    TRequestPlan plan;
    for (const auto& one : tables) {
        if (auto refusal = PlanOneOfMany(plan, c, first, one)) {
            return *refusal;
        }
    }
    return plan;
}

} // namespace

DECL_PLANNER(CreateCopyTable, PlanCopyTable)
DECL_PLANNER(CreateConsistentCopyTables, PlanConsistentCopy)

// For requests that add own parts before the copy.
bool CreateConsistentCopyTables(TOperationId id, const TTxTransaction& tx, TOperationContext& context, TVector<ISubOperation::TPtr>& result) {
    return BuildPartsInto(PlanConsistentCopy({*context.SS, id, tx, context.Ctx, context}), id, result);
}

THashSet<TString> GetLocalSequences(TOperationContext& context, const TPath& table) {
    return LocalSequences(*context.SS, table);
}

void AddCopySequences(TOperationId id, const TTxTransaction& tx, TOperationContext& context,
    TVector<ISubOperation::TPtr>& result, const TPath& srcTable, const TString& dstPath)
{
    TRequestPlan plan;
    PlanSequences(plan, *context.SS, srcTable, dstPath, tx.GetFailOnExist());
    plan.BuildInto(result, id);
}

} // namespace NKikimr::NSchemeShard
