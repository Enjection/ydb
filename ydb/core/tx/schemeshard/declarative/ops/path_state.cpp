#include <ydb/core/tx/schemeshard/declarative/declared.h>
#include <ydb/core/tx/schemeshard/declarative/plan.h>
#include <ydb/core/tx/schemeshard/schemeshard__operation_change_path_state.h>
#include <ydb/core/tx/schemeshard/schemeshard__operation_states.h>

namespace NKikimr::NSchemeShard {

namespace {

using namespace NDecl;

// Leaves the path in the state that the request asks for.
class TKeepTargetState: public TDone {
public:
    explicit TKeepTargetState(TOperationId id)
        : TDone(id)
    {
    }

    bool ProgressState(TOperationContext& context) override {
        const auto state = *context.SS->FindTx(OperationId)->TargetPathTargetState;
        return TDone(OperationId, static_cast<TPathElement::EPathState>(state)).ProgressState(context);
    }
};

template <class TContext>
TPath ResolveChanged(const TContext& c) {
    return c.Resolve(JoinPath({c.Tx.GetWorkingDir(), c.Tx.GetChangePathState().GetPath()}));
}

std::optional<TRefusal> CheckChanged(const TPath& path) {
    const auto checks = path.Check();
    checks
        .NotEmpty()
        .IsAtLocalSchemeShard()
        .IsResolved()
        .NotUnderDeleting();
    return checks ? std::nullopt : std::make_optional(TRefusal::From(checks));
}

struct TChangePathState {
    static constexpr TPartDesc Desc{
        .Name = "TChangePathStateOp",
        .Type = TTxState::TxChangePathState,
        .Kind = EKind::Own,
    };
    // The part does not wait for its plan step.
    using TSteps = TChain<
        NStep::TOwn<TTxState::Propose, TEmptyPropose>,
        NStep::TOwn<TTxState::Done, TKeepTargetState>>;

    static void Resolve(TCheckContext& c) {
        c.Target = ResolveChanged(c);
    }

    static TChecked<> Check(const TCheckContext& c) {
        if (auto refusal = CheckChanged(c.Target)) {
            return *refusal;
        }
        return TNothing{};
    }

    static void Apply(TApplyContext& c, TNothing&) {
        const auto state = c.Tx.GetChangePathState().GetTargetState();
        c.CreateTx(Desc.Type, c.PathId()).TargetPathTargetState = state;
        c.Changes.EditPath(c.PathId()).PathState = state;
    }
};

TPlanned PlanChangePathState(const TPlanContext& c) {
    if (!c.Tx.HasChangePathState()) {
        return TRefusal{NKikimrScheme::StatusInvalidParameter, "Missing ChangePathState"};
    }
    if (!c.Tx.GetChangePathState().HasPath()) {
        return TRefusal{NKikimrScheme::StatusInvalidParameter, "Missing Path in ChangePathState"};
    }
    if (!c.Tx.GetChangePathState().HasTargetState()) {
        return TRefusal{NKikimrScheme::StatusInvalidParameter, "Missing TargetState in ChangePathState"};
    }
    if (auto refusal = CheckChanged(ResolveChanged(c))) {
        return *refusal;
    }
    TRequestPlan plan;
    plan.Add(DECL_PART(CreateChangePathState), c.Tx);
    return plan;
}

} // namespace

DECL_PART_FACTORY(CreateChangePathState, TChangePathState)

ISubOperation::TPtr CreateChangePathState(TOperationId id, TTxState::ETxState state, TOperationContext&) {
    return CreateChangePathState(id, state);
}

DECL_PLANNER(CreateChangePathState, PlanChangePathState)

// For requests that add this part to their own list.
bool CreateChangePathState(TOperationId id, const TTxTransaction& tx, TOperationContext& context, TVector<ISubOperation::TPtr>& result) {
    return NDecl::BuildPartsInto(PlanChangePathState({*context.SS, id, tx, context.Ctx, context}), id, result);
}

} // namespace NKikimr::NSchemeShard
