#include <ydb/core/tx/schemeshard/declarative/declared.h>

namespace NKikimr::NSchemeShard {

namespace {

using namespace NDecl;

struct TCreateView {
    static constexpr TPartDesc Desc{
        .Name = "TCreateView",
        .Type = TTxState::TxCreateView,
        .Kind = EKind::Create,
        .Target = NKikimrSchemeOp::EPathTypeView,
    };
    using TObject = TViewInfo;
    using TSteps = TChain<NStep::TPlan<>, NStep::TDone>;

    static TString Name(const TTxTransaction& tx) {
        return tx.GetCreateView().GetName();
    }

    static TChecked<> Check(const TCheckContext&) {
        return TNothing{};
    }

    static void Apply(TApplyContext& c, TNothing&) {
        TViewInfo::TPtr view = new TViewInfo();
        view->AlterVersion = 1;
        view->QueryText = c.Tx.GetCreateView().GetQueryText();
        view->CapturedContext = c.Tx.GetCreateView().GetCapturedContext();
        c.Changes.Create(c.PathId(), view);
    }
};

struct TDropView {
    static constexpr TPartDesc Desc{
        .Name = "TDropView",
        .Type = TTxState::TxDropView,
        .Kind = EKind::Drop,
        .Target = NKikimrSchemeOp::EPathTypeView,
    };
    using TObject = TViewInfo;
    using TSteps = TChain<NStep::TPlan<>, NStep::TDone>;

    static TChecked<> Check(const TCheckContext&) {
        return TNothing{};
    }

    static void Apply(TApplyContext&, TNothing&) {
    }
};

} // namespace

DECL_REQUEST_NAME(ESchemeOpCreateView, CreateView)
DECL_PART_FACTORY(CreateNewView, TCreateView)
DECL_PART_FACTORY(CreateDropView, TDropView)

} // namespace NKikimr::NSchemeShard
