#include <ydb/core/tx/schemeshard/declarative/declared.h>
#include <ydb/core/tx/schemeshard/declarative/rules.h>

#include <ydb/core/sys_view/common/path.h>

namespace NKikimr::NSchemeShard {

namespace {

using namespace NDecl;

struct TMkDir {
    static constexpr TPartDesc Desc{
        .Name = "TMkDir",
        .Type = TTxState::TxMkDir,
        .Kind = EKind::Create,
        .Target = NKikimrSchemeOp::EPathTypeDir,
    };
    using TObject = void;
    using TSteps = TChain<NStep::TPlan<>, NStep::TDone>;

    static TString Name(const TTxTransaction& tx) {
        return tx.GetMkDir().GetName();
    }

    static std::optional<TRefusal> CheckRequest(const TCheckContext& c) {
        if (!c.Tx.HasTempDirOwnerActorId()) {
            return std::nullopt;
        }
        if (!c.SS.EnableTempTables) {
            return TRefusal{NKikimrScheme::StatusPreconditionFailed, "It is not allowed to create temporary objects: " + Name(c.Tx)};
        }
        if (c.Tx.GetAllowCreateInTempDir()) {
            return TRefusal{NKikimrScheme::StatusPreconditionFailed,
                "Can't create temporary directory while flag AllowCreateInTempDir is set."
                " Temporary directory can't be created in another temporary directory."};
        }
        return std::nullopt;
    }

    static void ParentRule(const TCheckContext& c, const TPath::TChecker& checks) {
        CheckDirectory(checks);
        checks.FailOnRestrictedCreateInTempZone(c.Tx.GetAllowCreateInTempDir());
    }

    static void TargetRule(const TCheckContext& c, const TPath::TChecker& checks) {
        using enum NKikimrSchemeOp::EPathType;
        CheckNewName(c, checks, {EPathTypeDir, EPathTypeSubDomain, EPathTypeExtSubDomain, EPathTypeColumnStore}, !c.Tx.GetFailOnExist());
        if (checks) {
            checks
                .IsValidLeafName(c.UserToken)
                .IsValidACL(c.Tx.GetModifyACL().GetDiffACL());
        }
        if (checks && !c.SS.SystemBackupSIDs.contains(c.Owner)) {
            checks
                .DepthLimit()
                .DirChildrenLimit();
            if (Name(c.Tx) != NSysView::SysPathName) {
                checks.PathsLimit();
            }
        }
    }

    static TChecked<TUserAttributes::TPtr> Check(const TCheckContext& c) {
        TUserAttributes::TPtr attrs = new TUserAttributes(1);
        if (TString error; !attrs->ApplyPatch(EUserAttributesOp::MkDir, c.Tx.GetAlterUserAttributes(), error) || !attrs->CheckLimits(error)) {
            return TRefusal{NKikimrScheme::StatusInvalidParameter, error};
        }
        return attrs;
    }

    static void NewPath(const TCheckContext&, TUserAttributes::TPtr& attrs, TNewPath& path) {
        path.UserAttrs = attrs;
    }

    static void Apply(TApplyContext& c, TUserAttributes::TPtr&) {
        auto& dir = c.Changes.EditPath(c.PathId());
        dir.DirAlterVersion = 1;
        if (c.Tx.HasTempDirOwnerActorId()) {
            dir.TempDirOwnerActorId = ActorIdFromProto(c.Tx.GetTempDirOwnerActorId());
            c.OnComplete.UpdateTempDirsToMakeState(dir.TempDirOwnerActorId, c.PathId());
        }
    }

    static void OnPlan(TStepContext& c) {
        ++c.Changes.EditPath(c.PathId()).DirAlterVersion;
    }
};

struct TRmDir {
    static constexpr TPartDesc Desc{
        .Name = "TRmDir",
        .Type = TTxState::TxRmDir,
        .Kind = EKind::Drop,
        .Target = NKikimrSchemeOp::EPathTypeDir,
    };
    using TObject = void;
    // The part ends at its plan step, Done is not stored.
    using TSteps = TChain<NStep::TPlan<>>;

    static void TargetRule(const TCheckContext&, const TPath::TChecker& checks) {
        checks
            .NotEmpty()
            .NotUnderDomainUpgrade()
            .IsAtLocalSchemeShard()
            .IsResolved()
            .NotRoot()
            .NotDeleted()
            .NotUnderDeleting()
            .IsDirectory()
            .NotUnderOperation()
            .IsCommonSensePath()
            .NotChildren(NKikimrScheme::StatusNameConflict);
    }

    static TChecked<> Check(const TCheckContext&) {
        return TNothing{};
    }

    static void Apply(TApplyContext& c, TNothing&) {
        if (const auto& owner = c.Target->TempDirOwnerActorId) {
            c.OnComplete.UpdateTempDirsToRemoveState(owner, c.PathId());
        }
    }
};

} // namespace

DECL_REQUEST_NAME(ESchemeOpMkDir, MkDir)
DECL_PART_FACTORY(CreateMkDir, TMkDir)
DECL_PART_FACTORY(CreateRmDir, TRmDir)

} // namespace NKikimr::NSchemeShard
