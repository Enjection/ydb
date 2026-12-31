#include <ydb/core/tx/schemeshard/declarative/declared.h>

namespace NKikimr::NSchemeShard {

namespace {

using namespace NDecl;
using enum NKikimrScheme::EStatus;

// Local indexes live inside the ColumnShards of their table. The paths here only show them.

struct TNewIndexPath {
    static void TargetRule(const TCheckContext& c, const TPath::TChecker& checks) {
        if (c.Target.IsResolved()) {
            checks
                .NotUnderDeleting()
                .FailOnExist(NKikimrSchemeOp::EPathTypeTableIndex, false);
        } else {
            checks
                .NotEmpty()
                .NotResolved();
        }
        if (checks) {
            checks
                .PathsLimit()
                .IsValidLeafName(c.UserToken);
        }
    }
};

void FinishIndex(TStepContext& c) {
    c.Changes.Replace(c.PathId(), c.SS.Indexes.at(c.PathId())->AlterData);
}

struct TCreateLocalIndex : TNewIndexPath {
    static constexpr TPartDesc Desc{
        .Name = "TCreateLocalIndex",
        .Type = TTxState::TxCreateLocalIndex,
        .Kind = EKind::Create,
        .Target = NKikimrSchemeOp::EPathTypeTableIndex,
        .Quiet = true,
    };
    using TObject = TTableIndexInfo;
    using TSteps = TChain<NStep::TPlan<>, NStep::TDone>;

    static TString Name(const TTxTransaction& tx) {
        return tx.GetCreateTableIndex().GetName();
    }

    static std::optional<TRefusal> CheckRequest(const TCheckContext& c) {
        if (!c.Tx.HasCreateTableIndex()) {
            return TRefusal{StatusInvalidParameter, "CreateTableIndex is not present"};
        }
        if (!c.Tx.GetCreateTableIndex().HasName()) {
            return TRefusal{StatusInvalidParameter, "Name is not present in CreateTableIndex"};
        }
        return std::nullopt;
    }

    static void ParentRule(const TCheckContext& c, const TPath::TChecker& checks) {
        checks
            .NotUnderDomainUpgrade()
            .IsAtLocalSchemeShard()
            .IsResolved()
            .NotDeleted()
            .NotUnderDeleting()
            .IsColumnTable();
        if (c.Tx.GetCreateTableIndex().GetState() != NKikimrSchemeOp::EIndexStateReady) {
            checks.NotUnderOperation();
        } else if (!c.Tx.GetInternal()) {
            checks
                .IsUnderCreating(StatusNameConflict)
                .IsUnderTheSameOperation(c.Id.GetTxId());
        } else if (checks && c.Parent.IsUnderOperation()) { // the migration of indexes comes with a table at rest
            checks.IsUnderTheSameOperation(c.Id.GetTxId());
        }
    }

    static TChecked<TTableIndexInfo::TPtr> Check(const TCheckContext& c) {
        TString error;
        auto index = TTableIndexInfo::Create(c.Tx.GetCreateTableIndex(), error);
        if (!index) {
            return TRefusal{StatusInvalidParameter, error};
        }
        return index;
    }

    static void Apply(TApplyContext& c, TTableIndexInfo::TPtr& index) {
        c.Changes.Create(c.PathId(), index);
    }

    static void OnPlan(TStepContext& c) {
        FinishIndex(c);
    }
};

// Local indexes change only together with their table.
struct TTableOfTheSameRequest {
    static void ParentRule(const TCheckContext& c, const TPath::TChecker& checks) {
        checks
            .NotEmpty()
            .NotUnderDomainUpgrade()
            .IsAtLocalSchemeShard()
            .IsResolved()
            .NotDeleted()
            .IsColumnTable()
            .IsUnderOperation()
            .IsUnderTheSameOperation(c.Id.GetTxId());
    }
};

struct TAlterLocalIndex : TTableOfTheSameRequest {
    static constexpr TPartDesc Desc{
        .Name = "TAlterLocalIndex",
        .Type = TTxState::TxAlterLocalIndex,
        .Kind = EKind::Alter,
        .Target = NKikimrSchemeOp::EPathTypeTableIndex,
    };
    using TObject = TTableIndexInfo;
    using TSteps = TChain<NStep::TPlan<>, NStep::TDone>;

    static TString Name(const TTxTransaction& tx) {
        return tx.GetAlterTableIndex().GetName();
    }

    static std::optional<TRefusal> CheckRequest(const TCheckContext& c) {
        if (!c.Tx.HasAlterTableIndex()) {
            return TRefusal{StatusInvalidParameter, "AlterTableIndex is not present"};
        }
        if (!c.Tx.GetAlterTableIndex().HasName()) {
            return TRefusal{StatusInvalidParameter, "Name is not present in AlterTableIndex"};
        }
        return std::nullopt;
    }

    static void ParentRule(const TCheckContext& c, const TPath::TChecker& checks) {
        TTableOfTheSameRequest::ParentRule(c, checks);
        checks.NotUnderDeleting();
    }

    static void TargetRule(const TCheckContext&, const TPath::TChecker& checks) {
        checks
            .NotEmpty()
            .IsResolved()
            .NotDeleted()
            .NotUnderDeleting()
            .IsTableIndex();
    }

    // Each type of a local index has its own form of the description.
    static bool IsValid(const TTableIndexInfo& index) {
        const auto& description = index.SpecializedIndexDescription;
        switch (index.Type) {
        case NKikimrSchemeOp::EIndexTypeLocalBloomFilter:
            return std::holds_alternative<NKikimrSchemeOp::TBloomFilter>(description);
        case NKikimrSchemeOp::EIndexTypeLocalBloomNgramFilter:
            return std::holds_alternative<NKikimrSchemeOp::TBloomNGrammFilter>(description);
        case NKikimrSchemeOp::EIndexTypeLocalMinMax:
        case NKikimrSchemeOp::EIndexTypeLocalCountMinSketch:
            return std::holds_alternative<std::monostate>(description);
        default:
            return false;
        }
    }

    static TChecked<TTableIndexInfo::TPtr> Check(const TCheckContext& c) {
        const auto index = c.SS.Indexes.Value(c.Target->PathId, nullptr);
        if (!index || index->AlterData) {
            return TRefusal{StatusMultipleModifications, "Index is already being altered"};
        }
        TString error;
        const auto request = TTableIndexInfo::Create(c.Tx.GetAlterTableIndex(), error);
        if (!request) {
            return TRefusal{StatusInvalidParameter, error};
        }
        const auto altered = request->AlterData;
        if (altered->Type != index->Type) {
            return TRefusal{StatusInvalidParameter, TStringBuilder() << "Cannot alter index type from "
                << NKikimrSchemeOp::EIndexType_Name(index->Type) << " to " << NKikimrSchemeOp::EIndexType_Name(altered->Type)};
        }
        if (!IsValid(*index) || !IsValid(*altered)) {
            return TRefusal{StatusSchemeError, TStringBuilder() << "Unexpected description of a local index with type "
                << NKikimrSchemeOp::EIndexType_Name(index->Type)};
        }
        return altered;
    }

    static void Apply(TApplyContext& c, TTableIndexInfo::TPtr& altered) {
        const auto next = c.Changes.Edit<TTableIndexInfo>(c.PathId()).CreateNextVersion();
        if (!altered->IndexKeys.empty()) {
            next->IndexKeys = altered->IndexKeys;
        }
        next->State = NKikimrSchemeOp::EIndexStateReady;
        next->SpecializedIndexDescription = altered->SpecializedIndexDescription;
    }

    static void OnPlan(TStepContext& c) {
        FinishIndex(c);
        c.Changes.ChildrenChanged(c.ParentPathId());
    }
};

struct TDropLocalIndex : TTableOfTheSameRequest {
    static constexpr TPartDesc Desc{
        .Name = "TDropLocalIndex",
        .Type = TTxState::TxDropLocalIndex,
        .Kind = EKind::Drop,
        .Target = NKikimrSchemeOp::EPathTypeTableIndex,
        .Quiet = true,
    };
    using TObject = TTableIndexInfo;
    using TSteps = TChain<NStep::TPlan<>, NStep::TDone>;

    static std::optional<TRefusal> CheckRequest(const TCheckContext& c) {
        return c.Tx.HasDrop() ? std::nullopt : std::make_optional(TRefusal{StatusInvalidParameter, "Drop is not present"});
    }

    static void TargetRule(const TCheckContext&, const TPath::TChecker& checks) {
        checks
            .NotEmpty()
            .NotUnderDomainUpgrade()
            .IsAtLocalSchemeShard()
            .IsResolved()
            .NotDeleted()
            .IsTableIndex()
            .NotUnderDeleting()
            .NotUnderOperation();
    }

    static TChecked<> Check(const TCheckContext&) {
        return TNothing{};
    }

    static void Apply(TApplyContext&, TNothing&) {
    }
};

// Renames an index, or takes it along when its table is moved: then the source is a full path.
struct TMoveLocalIndex : TNewIndexPath {
    static constexpr TPartDesc Desc{
        .Name = "TMoveLocalIndex",
        .Type = TTxState::TxMoveLocalIndex,
        .Kind = EKind::Create,
        .Target = NKikimrSchemeOp::EPathTypeTableIndex,
        .Quiet = true,
    };
    using TObject = TTableIndexInfo;
    using TSteps = TChain<NStep::TPlan<>, NStep::TDone>;

    struct TData {
        TPath Source;
        TTableIndexInfo::TPtr Index;
    };

    static TPath Source(const TCheckContext& c) {
        const auto& move = c.Tx.GetMoveIndex();
        return move.GetSrcPath().StartsWith('/') ? c.Resolve(move.GetSrcPath()) : c.Resolve(move.GetTablePath()).Child(move.GetSrcPath());
    }

    static void Resolve(TCheckContext& c) {
        const auto& move = c.Tx.GetMoveIndex();
        c.Parent = c.Resolve(move.GetTablePath());
        if (!c.Parent.IsResolved()) {
            return;
        }
        c.Target = TPath::ResolveWithInactive(c.Id, c.Parent.PathString() + "/" + move.GetDstPath(), c.Raw());
        c.Parent = c.Target.Parent();
    }

    static NKikimrSchemeOp::TOlapIndexDescription* FindInSchema(NKikimrSchemeOp::TColumnTableDescription& table, const TString& name) {
        return FindIfPtr(*table.MutableSchema()->MutableIndexes(), [&](const auto& index) { return index.GetName() == name; });
    }

    static std::optional<TRefusal> CheckRequest(const TCheckContext& c) {
        if (!c.Parent.IsResolved()) {
            return std::nullopt; // the rule of the parent tells it
        }
        const auto& move = c.Tx.GetMoveIndex();
        if (move.GetDstPath().Contains('/')) {
            return TRefusal{StatusSchemeError, TStringBuilder() << "Index name '" << move.GetDstPath() << "' is a path"};
        }
        const auto source = Source(c);
        if (!source.IsResolved() || source.IsDeleted()) {
            return TRefusal{StatusPathDoesNotExist, TStringBuilder() << "Source index '" << move.GetSrcPath() << "' not found"};
        }
        const auto checks = source.Check();
        checks
            .IsTableIndex()
            .NotUnderDeleting()
            .NotUnderOperation();
        if (!checks) {
            return TRefusal::From(checks);
        }
        if (source->ParentPathId == c.Parent->PathId
            && !FindInSchema(c.SS.ColumnTables.GetVerifiedPtr(c.Parent->PathId)->Description, source.LeafName()))
        {
            return TRefusal{StatusSchemeError, TStringBuilder() << "Index '" << source.LeafName() << "' is not present in column table schema "
                << "(scheme tree and column table schema are out of sync)"};
        }
        return std::nullopt;
    }

    static void ParentRule(const TCheckContext& c, const TPath::TChecker& checks) {
        checks
            .NotEmpty()
            .IsResolved()
            .NotDeleted()
            .IsUnderOperation()
            .IsUnderTheSameOperation(c.Id.GetTxId())
            .IsColumnTable();
    }

    static TChecked<TData> Check(const TCheckContext& c) {
        const auto path = Source(c);
        const auto& source = *c.SS.Indexes.at(path->PathId);
        const auto index = TTableIndexInfo::NotExistedYet(source.Type);
        const auto copy = index->CreateNextVersion();
        copy->IndexKeys = source.IndexKeys;
        copy->IndexDataColumns = source.IndexDataColumns;
        copy->State = source.State;
        copy->SpecializedIndexDescription = source.SpecializedIndexDescription;
        return TData{path, index};
    }

    static TPathId SourcePath(const TCheckContext&, const TData& data) {
        return data.Source->PathId;
    }

    static void Apply(TApplyContext& c, TData& data) {
        c.Changes.Create(c.PathId(), data.Index);
        c.Changes.LockPath(data.Source->PathId, TPathElement::EPathState::EPathStateMoving);
        c.Changes.EditPath(data.Source->PathId).DropTxId = c.Id.GetTxId();
    }

    static void OnPlan(TStepContext& c) {
        FinishIndex(c);

        const auto source = c.TxState.SourcePathId;
        auto& table = c.Changes.Edit<TColumnTableInfo>(c.ParentPathId());
        if (auto* index = FindInSchema(table.Description, c.SS.PathsById.at(source)->Name)) {
            index->SetName(c.Target.LeafName());
        }
        ++table.AlterVersion;

        c.Changes.DropPath(source, c.Step);
        c.Changes.Remove<TTableIndexInfo>(source);
    }
};

} // namespace

DECL_PART_FACTORY(CreateNewColumnTableLocalIndex, TCreateLocalIndex)
DECL_PART_FACTORY(CreateAlterColumnTableLocalIndex, TAlterLocalIndex)
DECL_PART_FACTORY(CreateDropColumnTableLocalIndex, TDropLocalIndex)
DECL_PART_FACTORY(CreateMoveColumnTableLocalIndex, TMoveLocalIndex)

} // namespace NKikimr::NSchemeShard
