#include <ydb/core/tx/schemeshard/declarative/plan.h>

#include <ydb/core/base/path.h>
#include <ydb/core/base/table_index.h>

namespace NKikimr::NSchemeShard {

namespace {

using namespace NDecl;
using enum NKikimrScheme::EStatus;

// All tables of the tree are truncated together. A tree that looks unusual is refused:
// to forget one of its tables is worse than to do nothing.

std::optional<TRefusal> AddTable(TRequestPlan& plan, const TPlanContext& c, const TPath& table) {
    const auto checks = table.Check();
    checks
        .NotEmpty()
        .NotUnderDomainUpgrade()
        .NotDeleted()
        .NotBackupTable()
        .NotUnderOperation();
    if (!checks) {
        return TRefusal::From(checks);
    }
    auto tx = TransactionTemplate(TString(ExtractParent(table.PathString())), NKikimrSchemeOp::ESchemeOpTruncateTable);
    tx.SetInternal(c.Tx.GetInternal());
    tx.MutableTruncateTable()->SetTableName(table.LeafName());
    plan.Add(DECL_PART(CreateTruncateTable), tx);
    return std::nullopt;
}

struct TIndexLayout {
    TString Skipped;      // this table is filled only by the build of the index
    TString WithSequence; // this table has one sequence, the others have no children
};

TChecked<TIndexLayout> LayoutOf(const TTableIndexInfo& index) {
    switch (index.Type) {
        case NKikimrSchemeOp::EIndexTypeInvalid:
            break;
        case NKikimrSchemeOp::EIndexTypeGlobalAsync:
            return TRefusal{StatusPreconditionFailed, "Cannot truncate table with async indexes"};
        case NKikimrSchemeOp::EIndexTypeGlobalVectorKmeansTree:
        case NKikimrSchemeOp::EIndexTypeGlobalHnsw:
            return index.IndexKeys.size() > 1
                ? TIndexLayout{.WithSequence = NTableIndex::NKMeans::PrefixTable}
                : TIndexLayout{.Skipped = NTableIndex::NKMeans::LevelTable};
        case NKikimrSchemeOp::EIndexTypeGlobalJsonCompact:
        case NKikimrSchemeOp::EIndexTypeGlobalFulltextCompact:
        case NKikimrSchemeOp::EIndexTypeGlobalFulltextCompactRelevance:
            return TIndexLayout{.WithSequence = NTableIndex::ImplTable};
        case NKikimrSchemeOp::EIndexTypeGlobal:
        case NKikimrSchemeOp::EIndexTypeGlobalUnique:
        case NKikimrSchemeOp::EIndexTypeGlobalJson:
        case NKikimrSchemeOp::EIndexTypeGlobalFulltextPlain:
        case NKikimrSchemeOp::EIndexTypeGlobalFulltextRelevance:
        case NKikimrSchemeOp::EIndexTypeLocalBloomFilter:
        case NKikimrSchemeOp::EIndexTypeLocalBloomNgramFilter:
        case NKikimrSchemeOp::EIndexTypeLocalMinMax:
        case NKikimrSchemeOp::EIndexTypeLocalCountMinSketch:
            return TIndexLayout{};
    }
    return TRefusal{StatusPreconditionFailed, "Cannot truncate table with invalid indexes"};
}

std::optional<TRefusal> AddIndex(TRequestPlan& plan, const TPlanContext& c, const TPath& index) {
    const auto& info = *c.SS.Indexes.at(index->PathId);
    const auto checked = LayoutOf(info);
    if (const auto* refusal = std::get_if<TRefusal>(&checked)) {
        return *refusal;
    }
    if (TTableIndexInfo::IsLocalIndex(info.Type)) {
        return std::nullopt; // no tables
    }
    const auto& layout = std::get<TIndexLayout>(checked);

    for (const auto& [name, _] : index.Base()->GetChildren()) {
        const auto table = index.Child(name);
        if (table.IsDeleted() || name == layout.Skipped) {
            continue;
        }
        if (!table->IsTable()) {
            return TRefusal{StatusPreconditionFailed, "Cannot truncate table with unknown children"};
        }
        if (auto refusal = AddTable(plan, c, table)) {
            return refusal;
        }
        const auto& children = table.Base()->GetChildren();
        if (name == layout.WithSequence) {
            if (children.size() != 1 || !table.Child(children.begin()->first)->IsSequence()) {
                return TRefusal{StatusPreconditionFailed, table.PathString() + " should contain only 1 sequence"};
            }
        } else if (!children.empty()) {
            return TRefusal{StatusPreconditionFailed, "Index impl tables cannot contain children"};
        }
    }
    return std::nullopt;
}

TPlanned PlanTruncateTable(const TPlanContext& c) {
    const auto table = c.Resolve(JoinPath({c.Tx.GetWorkingDir(), c.Tx.GetTruncateTable().GetTableName()}));
    if (!table.IsResolved()) {
        return TRefusal{StatusPathDoesNotExist, "Path does not exist"};
    }
    TRequestPlan plan;
    if (table->IsColumnTable()) {
        plan.Add(DECL_PART(CreateTruncateTable), c.Tx);
        return plan;
    }
    if (!table->IsTable()) {
        return TRefusal{StatusPreconditionFailed, "TRUNCATE TABLE is only supported for tables and column tables"};
    }
    if (table.Parent()->IsTableIndex()) {
        return TRefusal{StatusPreconditionFailed, "Cannot truncate index"};
    }

    if (auto refusal = AddTable(plan, c, table)) {
        return *refusal;
    }
    for (const auto& [name, _] : table.Base()->GetChildren()) {
        const auto child = table.Child(name);
        if (child.IsDeleted() || child->IsSequence()) {
            continue;
        }
        if (child->IsCdcStream()) {
            return TRefusal{StatusPreconditionFailed, "Cannot truncate table with CDC streams"};
        }
        if (!child->IsTableIndex()) {
            return TRefusal{StatusPreconditionFailed, "Cannot truncate table with unknown children"};
        }
        if (auto refusal = AddIndex(plan, c, child)) {
            return *refusal;
        }
    }
    return plan;
}

} // namespace

DECL_PLANNER(CreateConsistentTruncateTable, PlanTruncateTable)

} // namespace NKikimr::NSchemeShard
