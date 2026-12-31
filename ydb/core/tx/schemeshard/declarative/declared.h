#pragma once

#include "steps.h"

#include <ydb/core/tx/schemeshard/schemeshard__op_traits.h>

namespace NKikimr::NSchemeShard::NDecl {

template <class TPart>
struct TOptionsOf {
    using type = TNothing;
};

template <class TPart>
    requires requires { typename TPart::TOptions; }
struct TOptionsOf<TPart> {
    using type = typename TPart::TOptions;
};

template <class TPart>
auto RunCheck(const TCheckContext& c, [[maybe_unused]] const typename TOptionsOf<TPart>::type& options) {
    if constexpr (requires { typename TPart::TOptions; }) {
        return TPart::Check(c, options);
    } else {
        return TPart::Check(c);
    }
}

// A part:
//   static constexpr TPartDesc Desc;
//   using TObject = <stored object>;      Create/Alter/Drop. The core erases it at the plan step of a drop
//   using TSteps = TChain<...>;
//   static TString Name(const TTxTransaction&);                      Create and Alter: the last part of the path
//   static TChecked<T> Check(const TCheckContext&);
//   static void Apply(TApplyContext&, T&);
// Optional:
//   static void Resolve(TCheckContext&);                             other ways to find Parent and Target
//   static std::optional<TRefusal> CheckRequest(const TCheckContext&);       after Resolve and before the path rules, for example flags
//   static void ParentRule(const TCheckContext&, const TPath::TChecker&);    instead of the common rule
//   static void TargetRule(const TCheckContext&, const TPath::TChecker&);    instead of the common rule
//   static void CheckTarget(const TCheckContext&, const TPath::TChecker&);   after the rule, for example limits
//   static void NewPath(const TCheckContext&, T&, TNewPath&);        attributes, backup, state of the new path
//   static bool CountsChildren(const TPathElement& parent, bool dropped);    see TChanges::SetVersionRule
//   static TPathId SourcePath(const TCheckContext&, const T&);      the second path of the transaction
//   static std::optional<TJoined> Join(TApplyContext&, const T&);   leave the work to an operation in flight
//   static std::optional<EStatus> ApplyNow(TApplyContext&, T&);      Alter: the status if it needs no transaction and has done all
//   static constexpr bool DropLater = true;                          the plan step only stores its number, a later step calls DropPath
//   static constexpr bool Branches = true;                           a step goes where it says in the transaction, not to the next one
//   struct TOptions;                                                 set by the factory, Check gets it as the second argument
//   static void OnPlan(TStepContext&);
//   static void OnForceDrop(TStepContext&);                          before the part is dropped with its database
template <class TPart>
class TDeclared final : public TSubOperation {
    static constexpr TPartDesc Desc = TPart::Desc;
    using TSteps = typename TPart::TSteps;
    static constexpr bool DropLater = requires { requires TPart::DropLater; };
    using TOptions = typename TOptionsOf<TPart>::type;
    using TData = std::variant_alternative_t<0, decltype(RunCheck<TPart>(std::declval<const TCheckContext&>(), std::declval<const TOptions&>()))>;

    const TOptions Options{};

    static_assert(std::is_same_v<decltype(TPart::Apply(std::declval<TApplyContext&>(), std::declval<TData&>())), void>, "Apply cannot refuse");

    TTxState::ETxState NextState(TTxState::ETxState state) const override {
        return TSteps::Next(state);
    }

    TSubOperationState::TPtr SelectStateFunc(TTxState::ETxState state) override {
        return TSteps::template Make<TDeclared>(state, OperationId);
    }

    void StateDone(TOperationContext& context) override {
        Log(context.Ctx, NActors::NLog::PRI_INFO, "step done", TStringBuilder() << "state: " << TTxState::StateName(GetState()));
        if constexpr (requires { TPart::Branches; }) {
            const auto stored = context.SS->FindTx(OperationId)->State;
            const auto next = stored == GetState() ? TTxState::Invalid : stored;
            SetState(next);
            if (next != TTxState::Invalid) {
                context.OnComplete.ActivateTx(OperationId);
            }
        } else {
            TSubOperation::StateDone(context);
        }
    }

    void Log(const TActorContext& ctx, NActors::NLog::EPriority priority, TStringBuf event, const TString& details) const {
        LOG_LOG_S(ctx, priority, NKikimrServices::FLAT_TX_SCHEMESHARD, Desc.Name << " " << event
            << ", operationId: " << OperationId << ", " << details);
    }

    static void Resolve(TCheckContext& c) {
        if constexpr (requires { TPart::Resolve(c); }) {
            TPart::Resolve(c);
        } else if constexpr (Desc.Kind == EKind::Drop) {
            const auto& drop = c.Tx.GetDrop();
            c.Target = drop.HasId()
                ? c.Resolve(c.SS.MakeLocalId(drop.GetId()))
                : c.Resolve(c.Tx.GetWorkingDir()).Dive(drop.GetName());
            if (c.Target.IsResolved() && !c.Target.Base()->IsRoot()) {
                c.Parent = c.Target.Parent();
            }
        } else if constexpr (Desc.Kind != EKind::Own) {
            c.Parent = c.Resolve(c.Tx.GetWorkingDir());
            c.Target = c.Parent.Child(TPart::Name(c.Tx));
        }
    }

    static std::optional<TRefusal> CheckPaths(const TCheckContext& c) {
        const auto parent = [&]() -> std::optional<TRefusal> {
            const auto checks = c.Parent.Check();
            if constexpr (requires { TPart::ParentRule(c, checks); }) {
                TPart::ParentRule(c, checks);
            } else {
                checks
                    .NotUnderDomainUpgrade()
                    .IsAtLocalSchemeShard()
                    .IsResolved()
                    .NotDeleted()
                    .NotUnderDeleting()
                    .IsCommonSensePath()
                    .IsLikeDirectory();
                if constexpr (Desc.Kind == EKind::Create) {
                    checks.FailOnRestrictedCreateInTempZone();
                }
            }
            return checks ? std::nullopt : std::make_optional(TRefusal::From(checks));
        };

        if constexpr (Desc.Kind == EKind::Create) {
            if (auto refusal = parent()) {
                return refusal;
            }
            const auto checks = c.Target.Check();
            if constexpr (requires { TPart::TargetRule(c, checks); }) {
                TPart::TargetRule(c, checks);
            } else {
                checks.IsAtLocalSchemeShard();
                if (c.Target.IsResolved()) {
                    checks
                        .NotUnderDeleting()
                        .FailOnExist(Desc.Target, !c.Tx.GetFailOnExist());
                } else {
                    checks
                        .NotEmpty()
                        .NotResolved();
                }
                if (checks) {
                    checks
                        .IsValidLeafName(c.UserToken)
                        .DepthLimit()
                        .PathsLimit()
                        .DirChildrenLimit()
                        .IsValidACL(c.Tx.GetModifyACL().GetDiffACL());
                }
            }
            if constexpr (requires { TPart::CheckTarget(c, checks); }) {
                if (checks) {
                    TPart::CheckTarget(c, checks);
                }
            }
            return checks ? std::nullopt : std::make_optional(TRefusal::From(checks));
        } else {
            const auto checks = c.Target.Check();
            if constexpr (requires { TPart::TargetRule(c, checks); }) {
                TPart::TargetRule(c, checks);
            } else {
                checks
                    .NotEmpty()
                    .NotUnderDomainUpgrade()
                    .IsAtLocalSchemeShard()
                    .IsResolved()
                    .NotDeleted()
                    .FailOnWrongType(Desc.Target)
                    .NotUnderDeleting()
                    .NotUnderOperation()
                    .IsCommonSensePath();
            }
            if constexpr (requires { TPart::CheckTarget(c, checks); }) {
                if (checks) {
                    TPart::CheckTarget(c, checks);
                }
            }
            if (!checks) {
                return TRefusal::From(checks);
            }
            if constexpr (requires (const TPath::TChecker& p) { TPart::ParentRule(c, p); }) {
                return parent();
            }
            return std::nullopt;
        }
    }

    static void NameTarget(const TPath& target, TProposeResponse& result) {
        if (target.IsResolved() && !target.IsDeleted()) {
            result.SetPathId(target.Base()->PathId.LocalPathId);
        }
    }

    // Tells the client which object stands in the way.
    static void DescribeTarget(const TPath& target, TProposeResponse& result) {
        if (!target.IsResolved()) {
            return;
        }
        const auto& path = *target.Base();
        if constexpr (Desc.Kind == EKind::Drop) {
            if (path.PathType == Desc.Target && (path.PlannedToDrop() || path.Dropped())) {
                result.SetPathDropTxId(ui64(path.DropTxId));
                result.SetPathId(path.PathId.LocalPathId);
            }
        } else if constexpr (Desc.Kind != EKind::Own) {
            result.SetPathCreateTxId(ui64(path.CreateTxId));
            result.SetPathId(path.PathId.LocalPathId);
        }
    }

    static TNewPath NewPath(const TCheckContext& c, TData& data) {
        TNewPath path{
            .Type = Desc.Target,
            .ACL = c.Tx.GetModifyACL().GetDiffACL(),
            .Quiet = Desc.Quiet,
            .ParentElsewhere = Desc.ParentElsewhere,
        };
        if constexpr (requires { TPart::NewPath(c, data, path); }) {
            TPart::NewPath(c, data, path);
        }
        return path;
    }

    static void SetVersionRule(TChanges& changes, bool dropped) {
        if constexpr (requires (const TPathElement& path) { TPart::CountsChildren(path, dropped); }) {
            changes.SetVersionRule([dropped](const TPathElement& path) { return TPart::CountsChildren(path, dropped); });
        }
    }

public:
    using TSubOperation::TSubOperation;

    TDeclared(const TOperationId& id, const TTxTransaction& tx, TOptions options)
        : TSubOperation(id, tx)
        , Options(std::move(options))
    {
    }

    const char* Name() const override {
        return Desc.Name;
    }

    bool ProgressState(TOperationContext& context) override {
        Log(context.Ctx, NActors::NLog::PRI_INFO, "step begins", TStringBuilder() << "state: " << TTxState::StateName(GetState()));
        return TSubOperation::ProgressState(context);
    }

    THolder<TProposeResponse> Propose(const TString& owner, TProposeContext& context) override {
        auto result = MakeHolder<TProposeResponse>(NKikimrScheme::StatusAccepted, ui64(OperationId.GetTxId()), context.SS->TabletID());

        // Part one: only reads.
        TCheckContext check(context, OperationId, Transaction, owner);
        Resolve(check);
        if constexpr (requires { TPart::CheckRequest(check); }) {
            if (auto refusal = TPart::CheckRequest(std::as_const(check))) {
                result->SetError(refusal->Status, refusal->Reason);
                return result;
            }
        }
        if constexpr (Desc.Kind != EKind::Own) {
            if (auto refusal = CheckPaths(check)) {
                result->SetError(refusal->Status, refusal->Reason);
                DescribeTarget(check.Target, *result);
                return result;
            }
        }
        auto checked = RunCheck<TPart>(check, Options);
        if (const auto* refusal = std::get_if<TRefusal>(&checked)) {
            result->SetError(refusal->Status, refusal->Reason);
            NameTarget(check.Target, *result);
            if (refusal->PathId) {
                result->SetPathId(refusal->PathId.LocalPathId);
            }
            if (refusal->DropTxId) {
                result->SetPathDropTxId(ui64(refusal->DropTxId));
            }
            if (refusal->CreateTxId) {
                result->SetPathCreateTxId(ui64(refusal->CreateTxId));
            }
            return result;
        }
        if (TString error; !context.SS->CheckApplyIf(Transaction, error)) {
            result->SetError(NKikimrScheme::StatusPreconditionFailed, error);
            NameTarget(check.Target, *result);
            return result;
        }
        auto& data = std::get<TData>(checked);

        // Part two: only changes. Nothing below can refuse.
        const auto guard = context.DbGuard();
        TChanges changes(context, OperationId);
        SetVersionRule(changes, false);
        TApplyContext apply{
            .SS = *context.SS,
            .Id = OperationId,
            .Tx = Transaction,
            .Owner = owner,
            .Ctx = context.Ctx,
            .Parent = check.Parent,
            .Target = check.Target,
            .Changes = changes,
            .OnComplete = context.OnComplete,
            .Propose = context,
        };
        if constexpr (requires { TPart::Join(apply, data); }) {
            if (const auto joined = TPart::Join(apply, data)) {
                changes.Commit();
                result->Record.SetTxId(ui64(joined->Operation.GetTxId()));
                result->SetError(NKikimrScheme::StatusAccepted, joined->Reason);
                return result;
            }
        }
        if constexpr (requires { TPart::ApplyNow(apply, data); }) {
            if (const auto status = TPart::ApplyNow(apply, data)) {
                changes.Commit();
                result->SetStatus(*status);
                if (*status == NKikimrScheme::StatusAccepted) {
                    context.OnComplete.DoneOperation(OperationId);
                }
                SetState(TTxState::Done);
                return result;
            }
        }
        if constexpr (Desc.Kind != EKind::Own) {
            if constexpr (Desc.Kind != EKind::Drop && !Desc.ParentElsewhere) {
                RegisterParentPathDependencies(OperationId, context, check.Parent);
            }
            if constexpr (Desc.Kind == EKind::Create) {
                changes.CreatePath(apply.Target, owner, NewPath(check, data));
                if constexpr (!Desc.Quiet && !Desc.ParentElsewhere) {
                    changes.Publish(apply.PathId());
                }
            } else if constexpr (Desc.Kind == EKind::Alter) {
                changes.LockPath(apply.PathId(), TPathElement::EPathState::EPathStateAlter);
            } else {
                changes.LockPath(apply.PathId(), TPathElement::EPathState::EPathStateDrop);
                if constexpr (!Desc.Quiet) {
                    if constexpr (!Desc.ParentElsewhere) {
                        changes.ChildrenChanged(apply.Target.Base()->ParentPathId);
                    }
                    changes.Publish(apply.PathId());
                }
            }
            if constexpr (requires { TPart::SourcePath(check, data); }) {
                apply.CreateTx(Desc.Type, apply.PathId(), TPart::SourcePath(check, data));
            } else {
                apply.CreateTx(Desc.Type, apply.PathId());
            }
            if constexpr (Desc.Kind == EKind::Drop) {
                apply.TxState->MinStep = TStepId(1); // a drop step of zero means "not dropped"
            }
            apply.ResultPathId = apply.PathId();
        }
        TPart::Apply(apply, data);
        Y_ABORT_UNLESS(apply.TxState && apply.TxState->TxType == Desc.Type);
        apply.TxState->State = TSteps::First;
        changes.Commit();

        if (apply.ResultPathId) {
            result->SetPathId(apply.ResultPathId.LocalPathId);
        }
        context.OnComplete.ActivateTx(OperationId);
        SetState(TSteps::First);
        Log(context.Ctx, NActors::NLog::PRI_NOTICE, "accepted", TStringBuilder() << "pathId: " << apply.TxState->TargetPathId
            << ", path: " << TPath::Init(apply.TxState->TargetPathId, context.SS).PathString());
        return result;
    }

    // The core takes back all changes of the request.
    void AbortPropose(TProposeContext&) override {
    }

    void AbortUnsafe(TTxId forceDropTxId, TOperationContext& context) override {
        Log(context.Ctx, NActors::NLog::PRI_NOTICE, "force dropped", TStringBuilder() << "by: " << forceDropTxId);
        if constexpr (requires (TStepContext& c) { TPart::OnForceDrop(c); }) {
            TChanges changes(context, OperationId);
            TStepContext step(context, OperationId, changes);
            TPart::OnForceDrop(step);
            changes.Commit();
        }
        if constexpr (Desc.Kind == EKind::Drop) {
            AbortUnsafeDropOperation(OperationId, forceDropTxId, context);
        } else {
            context.OnComplete.DoneOperation(OperationId);
        }
    }

    // Called by the plan step of the chain.
    static void PlanStep(TStepContext& c) {
        if constexpr (DropLater || TSteps::template Has<NStep::TDropAtBarrier>) {
            static_assert(Desc.Kind == EKind::Drop);
            c.Changes.KeepPlanStep(c.Step);
        } else {
            Effect(c);
        }
    }

    // What the part does to its path. At the plan step, or at the barrier after it.
    static void Effect(TStepContext& c) {
        const auto pathId = c.PathId();
        SetVersionRule(c.Changes, Desc.Kind == EKind::Drop);
        if constexpr (Desc.Kind == EKind::Create) {
            c.Changes.EditPath(pathId).StepCreated = c.Step;
            c.Target.Activate(); // a shadow path takes its name
            if constexpr (!Desc.ParentElsewhere) {
                c.Changes.ChildrenChanged(c.ParentPathId());
            }
            c.Changes.Publish(pathId);
        } else if constexpr (Desc.Kind == EKind::Alter) {
            c.Changes.Publish(pathId);
        } else if constexpr (Desc.Kind == EKind::Drop) {
            c.Changes.DropPath(pathId, c.Step, Desc.ParentElsewhere);
        }
        if constexpr (requires { TPart::OnPlan(c); }) {
            TPart::OnPlan(c);
        }
        if constexpr (Desc.Kind == EKind::Drop) {
            if constexpr (!std::is_void_v<typename TPart::TObject>) {
                if (!AppData()->DisableSchemeShardCleanupOnDropForTest) {
                    c.Changes.template Remove<typename TPart::TObject>(pathId);
                }
            }
        }
    }
};

} // namespace NKikimr::NSchemeShard::NDecl

// The two factories of a part: from a request and from a stored state. Use inside NKikimr::NSchemeShard.
#define DECL_PART_FACTORY(FACTORY, PART)                                              \
    ISubOperation::TPtr FACTORY(TOperationId id, const TTxTransaction& tx) {          \
        return MakeSubOperation<NDecl::TDeclared<PART>>(id, tx);                      \
    }                                                                                 \
    ISubOperation::TPtr FACTORY(TOperationId id, TTxState::ETxState state) {          \
        Y_ABORT_UNLESS(state != TTxState::Invalid);                                   \
        return MakeSubOperation<NDecl::TDeclared<PART>>(id, state);                   \
    }

// Name of the target in the request, for the registry of request types.
#define DECL_REQUEST_NAME(OPERATION, MESSAGE)                                         \
    namespace NOperation {                                                            \
    using T##OPERATION##Tag = TSchemeTxTraits<NKikimrSchemeOp::EOperationType::OPERATION>; \
    template <>                                                                       \
    std::optional<TString> GetTargetName<T##OPERATION##Tag>(T##OPERATION##Tag, const TTxTransaction& tx) { \
        return tx.Get##MESSAGE().GetName();                                           \
    }                                                                                 \
    template <>                                                                       \
    bool SetName<T##OPERATION##Tag>(T##OPERATION##Tag, TTxTransaction& tx, const TString& name) { \
        tx.Mutable##MESSAGE()->SetName(name);                                         \
        return true;                                                                  \
    }                                                                                 \
    }
