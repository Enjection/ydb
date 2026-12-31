#include <ydb/core/tx/schemeshard/declarative/declared.h>
#include <ydb/core/tx/schemeshard/declarative/rules.h>

namespace NKikimr::NSchemeShard {

namespace {

using namespace NDecl;

struct TCreateSysView {
    static constexpr TPartDesc Desc{
        .Name = "TCreateSysView",
        .Type = TTxState::TxCreateSysView,
        .Kind = EKind::Create,
        .Target = NKikimrSchemeOp::EPathTypeSysView,
        .Quiet = true,
    };
    using TObject = TSysViewInfo;
    using TSteps = TChain<NStep::TPlan<>, NStep::TDone>;

    static TString Name(const TTxTransaction& tx) {
        return tx.GetCreateSysView().GetName();
    }

    static void ParentRule(const TCheckContext&, const TPath::TChecker& checks) {
        checks
            .NotUnderDomainUpgrade()
            .IsAtLocalSchemeShard()
            .IsResolved()
            .NotDeleted()
            .NotUnderDeleting()
            .IsCommonSensePath()
            .IsSystemDirectory();
    }

    // The common rule without PathsLimit: the database does not pay for its system views.
    static void TargetRule(const TCheckContext& c, const TPath::TChecker& checks) {
        CheckNewName(c, checks, {Desc.Target}, !c.Tx.GetFailOnExist());
        if (checks) {
            checks
                .IsValidLeafName(c.UserToken)
                .DepthLimit()
                .DirChildrenLimit()
                .IsValidACL(c.Tx.GetModifyACL().GetDiffACL());
        }
    }

    static TChecked<> Check(const TCheckContext& c) {
        if (const auto type = c.Tx.GetCreateSysView().GetType(); !NKikimrSysView::ESysViewType_IsValid(type)) {
            return TRefusal{NKikimrScheme::StatusSchemeError, TStringBuilder() << "error: unsupported system view type " << type};
        }
        return TNothing{};
    }

    static void Apply(TApplyContext& c, TNothing&) {
        TSysViewInfo::TPtr view = new TSysViewInfo();
        view->AlterVersion = 1;
        view->Type = static_cast<NKikimrSysView::ESysViewType>(c.Tx.GetCreateSysView().GetType());
        c.Changes.Create(c.PathId(), view);
    }
};

struct TDropSysView {
    static constexpr TPartDesc Desc{
        .Name = "TDropSysView",
        .Type = TTxState::TxDropSysView,
        .Kind = EKind::Drop,
        .Target = NKikimrSchemeOp::EPathTypeSysView,
        .Quiet = true,
    };
    using TObject = TSysViewInfo;
    using TSteps = TChain<NStep::TPlan<>, NStep::TDone>;

    static TChecked<> Check(const TCheckContext&) {
        return TNothing{};
    }

    static void Apply(TApplyContext&, TNothing&) {
    }
};

} // namespace

DECL_REQUEST_NAME(ESchemeOpCreateSysView, CreateSysView)
DECL_PART_FACTORY(CreateNewSysView, TCreateSysView)
DECL_PART_FACTORY(CreateDropSysView, TDropSysView)

} // namespace NKikimr::NSchemeShard
