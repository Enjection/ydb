#pragma once

#include "part.h"

namespace NKikimr::NSchemeShard::NDecl {

enum class EReply {
    Done, // this tablet is finished
    Wait, // not for this request, or not yet
    Stop, // it will never succeed: the part stays where it is, visible in the monitoring
};

namespace NStep {

// Replies that no step expects are dropped, and a plan step that is repeated after a restart.
// Other internal events stay strict.
inline TSet<ui32> TabletEvents() {
    auto events = AllIncomingEvents();
    events.erase(TEvPrivate::TEvCompletePublication::EventType);
    events.erase(TEvPrivate::TEvCompleteBarrier::EventType);
    return events;
}

class TBase : public TSubOperationState {
    const char* const StepName;

    const char* Name() const override final { return StepName; }

protected:
    const TOperationId Id;
    const TTxState::ETxState Next;

    TBase(const char* name, TOperationId id, TTxState::ETxState next)
        : StepName(name)
        , Id(id)
        , Next(next)
    {
        IgnoreMessages(TabletEvents());
    }

    bool GoNext(TOperationContext& context) const {
        if (Next == TTxState::Invalid) { // a chain without Done
            const auto* tx = context.SS->FindTx(Id);
            context.OnComplete.ReleasePathState(Id, tx->TargetPathId, tx->IsDrop()
                ? TPathElement::EPathState::EPathStateNotExist
                : TPathElement::EPathState::EPathStateNoChanges);
            context.OnComplete.DoneOperation(Id);
        } else {
            NIceDb::TNiceDb db(context.GetDB());
            context.SS->ChangeTxState(db, Id, Next);
        }
        return true;
    }
};

// Asks Hive for the new tablets.
struct TCreateShards {
    static constexpr auto State = TTxState::CreateParts;

    template <class TPart, TTxState::ETxState Next>
    static TSubOperationState::TPtr Make(TOperationId id) {
        static_assert(Next == TTxState::ConfigureParts, "the common state always goes to ConfigureParts");
        return MakeHolder<TCreateParts>(id);
    }
};

// Hands the tablets over for deletion.
struct TDeleteShards {
    static constexpr auto State = TTxState::DeleteParts;

    // A tablet can repeat its reply to the step before.
    template <class TBase>
    struct TState : TBase {
        template <class... TArgs>
        explicit TState(TArgs... args) : TBase(args...) { this->IgnoreMessages(TabletEvents()); }
    };

    template <class TPart, TTxState::ETxState Next>
    static TSubOperationState::TPtr Make(TOperationId id) {
        if constexpr (Next == TTxState::Invalid) {
            return MakeHolder<TState<TDeletePartsAndDone>>(id);
        } else {
            return MakeHolder<TState<TDeleteParts>>(id, Next);
        }
    }
};

// The same after the plan step, as the last step of a chain without Done.
struct TDeleteShardsAfterPlan {
    static constexpr auto State = TTxState::ProposedDeleteParts;

    class TState : public TDeletePartsAndDone {
    public:
        explicit TState(TOperationId id) : TDeletePartsAndDone(id) {
            IgnoreMessages({TEvPrivate::TEvOperationPlan::EventType}); // the coordinator can repeat it
        }
    };

    template <class TPart, TTxState::ETxState Next>
    static TSubOperationState::TPtr Make(TOperationId id) {
        static_assert(Next == TTxState::Invalid, "it is the last step");
        return MakeHolder<TState>(id);
    }
};

// Waits until the tablets report the end of the plan step.
struct TWaitShards {
    static constexpr auto State = TTxState::ProposedWaitParts;

    template <class TPart, TTxState::ETxState Next>
    static TSubOperationState::TPtr Make(TOperationId id) {
        return MakeHolder<NTableState::TProposedWaitParts>(id, Next);
    }
};

struct TDone {
    static constexpr auto State = TTxState::Done;

    template <class TPart, TTxState::ETxState Next>
    static TSubOperationState::TPtr Make(TOperationId id) {
        static_assert(Next == TTxState::Invalid, "Done is the last step");
        return MakeHolder<NSchemeShard::TDone>(id);
    }
};

// The same for a request that chose the state of the path after it.
struct TDoneInTargetState {
    static constexpr auto State = TTxState::Done;

    class TState : public TBase {
    public:
        TState(TOperationId id, TTxState::ETxState next) : TBase("TDoneInTargetState", id, next) {}

        bool ProgressState(TOperationContext& context) override {
            const auto state = context.SS->FindTx(Id)->TargetPathTargetState;
            return (state ? NSchemeShard::TDone(Id, *state) : NSchemeShard::TDone(Id)).ProgressState(context);
        }
    };

    template <class TPart, TTxState::ETxState Next>
    static TSubOperationState::TPtr Make(TOperationId id) {
        static_assert(Next == TTxState::Invalid, "Done is the last step");
        return MakeHolder<TState>(id, Next);
    }
};

// Done for a part that has not locked its path.
struct TDoneUnlocked {
    static constexpr auto State = TTxState::Done;

    template <class TPart, TTxState::ETxState Next>
    static TSubOperationState::TPtr Make(TOperationId id) {
        static_assert(Next == TTxState::Invalid, "Done is the last step");
        return MakeHolder<NSchemeShard::TDone>(id, TPathElement::EPathState::EPathStateNoChanges);
    }
};

// A state class written by hand. It must store the next state itself.
template <TTxState::ETxState S, class TState>
struct TOwn {
    static constexpr auto State = S;

    template <class TPart, TTxState::ETxState Next>
    static TSubOperationState::TPtr Make(TOperationId id) {
        if constexpr (std::is_constructible_v<TState, TOperationId, TTxState::ETxState>) {
            return MakeHolder<TState>(id, Next);
        } else {
            return MakeHolder<TState>(id);
        }
    }
};

// Changes only stored state. Runs again after a restart, must give the same result.
// TAction: static void Run(TStepContext&)
template <TTxState::ETxState S, class TAction>
struct TLocal {
    static constexpr auto State = S;

    class TState : public TBase {
    public:
        TState(TOperationId id, TTxState::ETxState next) : TBase("TLocal", id, next) {}

        bool ProgressState(TOperationContext& context) override {
            TChanges changes(context, Id);
            TStepContext step(context, Id, changes);
            TAction::Run(step);
            changes.Commit();
            return GoNext(context);
        }
    };

    template <class TPart, TTxState::ETxState Next>
    static TSubOperationState::TPtr Make(TOperationId id) {
        return MakeHolder<TState>(id, Next);
    }
};

// Sends a request to each tablet of the part and collects replies.
// TQuestion:
//   using TReply = <event>;
//   static THolder<IEventBase> Request(TStepContext&, const TShardIdx&);
//   static TTabletId From(const TReply&);
//   static EReply OnReply(TStepContext&, const TShardIdx&, const TReply&);
//   optional static void Before(TStepContext&);                    once before the requests
//   optional static bool Asks(TStepContext&, const TShardIdx&);    default: all tablets of the part
//   optional static void After(TStepContext&);                     once when all have answered
//   optional static constexpr bool Repeats = true;                 a tablet that restarts before the end of the part is asked again
template <TTxState::ETxState S, class TQuestion>
struct TAsk {
    static constexpr auto State = S;

    class TState : public TBase {
        using TReply = typename TQuestion::TReply;

    protected:
        // Unsent messages are kept for the whole request: two parts can ask the same tablet.
        TPipeMessageId Cookie(const TShardIdx& shard) const {
            return {ui64(Id.GetSubTxId()), ui64(shard.GetLocalId())};
        }

    private:
        bool Finish(TOperationContext& context, TStepContext& step) {
            if constexpr (requires { TQuestion::After(step); }) {
                TQuestion::After(step);
            }
            step.Changes.Commit();
            return GoNext(context);
        }

    public:
        TState(TOperationId id, TTxState::ETxState next) : TBase("TAsk", id, next) {}

        using TBase::HandleReply;

        bool ProgressState(TOperationContext& context) override {
            TChanges changes(context, Id);
            TStepContext step(context, Id, changes);
            step.TxState.ClearShardsInProgress();

            if constexpr (requires { TQuestion::Before(step); }) {
                TQuestion::Before(step);
            }
            for (const auto& shard : step.TxState.Shards) {
                if constexpr (requires { TQuestion::Asks(step, shard.Idx); }) {
                    if (!TQuestion::Asks(step, shard.Idx)) {
                        continue;
                    }
                }
                step.TxState.ShardsInProgress.insert(shard.Idx);
                const auto tabletId = context.SS->ShardInfos.at(shard.Idx).TabletID;
                if (tabletId == InvalidTabletId) { // another part creates it; this step runs again after that
                    context.OnComplete.WaitShardCreated(shard.Idx, Id);
                    continue;
                }
                context.OnComplete.BindMsgToPipe(Id, tabletId, Cookie(shard.Idx), TQuestion::Request(step, shard.Idx).Release());
            }
            if (step.TxState.ShardsInProgress.empty()) {
                return Finish(context, step);
            }
            changes.Commit();
            return false;
        }

        bool HandleReply(TAutoPtr<TEventHandle<TReply>>& ev, TOperationContext& context) override {
            const auto& reply = *ev->Get();
            const auto tabletId = TQuestion::From(reply);
            const auto shardIdx = context.SS->GetShardIdx(tabletId);
            auto* tx = context.SS->FindTx(Id);
            if (!tx || !tx->ShardsInProgress.contains(shardIdx)) {
                return false; // a repeat, or a tablet of nobody
            }

            TChanges changes(context, Id);
            TStepContext step(context, Id, changes);
            switch (TQuestion::OnReply(step, shardIdx, reply)) {
            case EReply::Done:
                break;
            case EReply::Wait:
                changes.Commit();
                return false;
            case EReply::Stop:
                changes.Commit();
                LOG_CRIT_S(context.Ctx, NKikimrServices::FLAT_TX_SCHEMESHARD, "Operation " << Id << " cannot go on, tablet " << tabletId
                    << " refused: " << ISubOperationState::DebugReply(ev));
                return false;
            }

            step.TxState.ShardsInProgress.erase(shardIdx);
            if constexpr (!requires { requires TQuestion::Repeats; }) {
                context.OnComplete.UnbindMsgFromPipe(Id, tabletId, Cookie(shardIdx));
            }
            if (step.TxState.ShardsInProgress.empty()) {
                return Finish(context, step);
            }
            changes.Commit();
            return false;
        }
    };

    template <class TPart, TTxState::ETxState Next>
    static TSubOperationState::TPtr Make(TOperationId id) {
        return MakeHolder<TState>(id, Next);
    }
};

// TAsk where the first reply only brings the data for a second request to the same tablet.
// After a restart it begins with the first request again.
// TQuestion, in addition:
//   using TFirstReply = <event>;
//   static THolder<IEventBase> Next(TStepContext&, const TShardIdx&, const TFirstReply&);    null: not a success, wait
template <TTxState::ETxState S, class TQuestion>
struct TAskTwice {
    static constexpr auto State = S;

    class TState : public TAsk<S, TQuestion>::TState {
        using TOnce = typename TAsk<S, TQuestion>::TState;

    public:
        using TOnce::TOnce;
        using TOnce::HandleReply;

        bool HandleReply(TAutoPtr<TEventHandle<typename TQuestion::TFirstReply>>& ev, TOperationContext& context) override {
            const auto& reply = *ev->Get();
            const auto tabletId = TQuestion::From(reply);
            const auto shardIdx = context.SS->GetShardIdx(tabletId);
            const auto* tx = context.SS->FindTx(this->Id);
            if (!tx || !tx->ShardsInProgress.contains(shardIdx)) {
                return false;
            }

            TChanges changes(context, this->Id);
            TStepContext step(context, this->Id, changes);
            if (auto next = TQuestion::Next(step, shardIdx, reply)) {
                // Takes the place of the first request among the unsent messages.
                context.OnComplete.BindMsgToPipe(this->Id, tabletId, this->Cookie(shardIdx), next.Release());
            }
            changes.Commit();
            return false;
        }
    };

    template <class TPart, TTxState::ETxState Next>
    static TSubOperationState::TPtr Make(TOperationId id) {
        return MakeHolder<TState>(id, Next);
    }
};

// Proposes one transaction body to all DataShards of the table.
// TNotice: static void Fill(TStepContext&, NKikimrTxDataShard::TFlatSchemeTransaction&);
//          optional static void FillShard(TStepContext&, const TTxState::TShardOperation&, NKikimrTxDataShard::TFlatSchemeTransaction&);
//          optional static void FillEvent(TStepContext&, TEvDataShard::TEvProposeTransaction&);
//          or static TString Body(TStepContext&, const TShardIdx&, TMessageSeqNo);    instead of Fill
template <class TNotice, TTxState::ETxState S = TTxState::ConfigureParts>
struct TProposeToDataShards {
    static constexpr auto State = S;

    class TState : public TBase {
        // Makes the body for one shard.
        static std::function<TString(const TTxState::TShardOperation&)> Bodies(TStepContext& step, TMessageSeqNo seqNo) {
            if constexpr (requires { TNotice::Body(step, TShardIdx(), seqNo); }) {
                return [&step, seqNo](const auto& shard) { return TNotice::Body(step, shard.Idx, seqNo); };
            } else {
                NKikimrTxDataShard::TFlatSchemeTransaction body;
                step.SS.FillSeqNo(body, seqNo);
                TNotice::Fill(step, body);
                if constexpr (requires { TNotice::FillShard(step, step.TxState.Shards[0], body); }) {
                    return [&step, body](const auto& shard) {
                        auto own = body;
                        TNotice::FillShard(step, shard, own);
                        return own.SerializeAsString();
                    };
                } else {
                    return [common = body.SerializeAsString()](const auto&) { return common; };
                }
            }
        }

    public:
        TState(TOperationId id, TTxState::ETxState next) : TBase("TProposeToDataShards", id, next) {}

        using TBase::HandleReply;

        bool ProgressState(TOperationContext& context) override {
            TChanges changes(context, Id);
            TStepContext step(context, Id, changes);
            auto& tx = step.TxState;
            if (NTableState::CheckPartitioningChangedForTableModification(tx, context)) {
                NTableState::UpdatePartitioningForTableModification(Id, tx, context);
            }

            tx.ClearShardsInProgress();
            const auto body = Bodies(step, context.SS->StartRound(tx));
            for (const auto& shard : tx.Shards) {
                auto ev = context.SS->MakeDataShardProposal(tx.TargetPathId, Id, body(shard), context.Ctx);
                if constexpr (requires { TNotice::FillEvent(step, *ev); }) {
                    TNotice::FillEvent(step, *ev);
                }
                context.OnComplete.BindMsgToPipe(Id, context.SS->ShardInfos.at(shard.Idx).TabletID, shard.Idx, ev.Release());
            }
            tx.UpdateShardsInProgress(); // all of them, a tablet that was just created too
            changes.Commit();
            return false;
        }

        bool HandleReply(TEvDataShard::TEvProposeTransactionResult::TPtr& ev, TOperationContext& context) override {
            return NTableState::CollectProposeTransactionResults(Id, ev, context);
        }
    };

    template <class TPart, TTxState::ETxState Next>
    static TSubOperationState::TPtr Make(TOperationId id) {
        static_assert(Next == TTxState::Propose, "the common collector always goes to Propose");
        return MakeHolder<TState>(id, Next);
    }
};

// Proposes a schema transaction to all ColumnShards of the part. DropParts is the state of the drops.
// TBody: static void Fill(TStepContext&, NKikimrTxColumnShard::TSchemaTxBody&);       one body for all tablets
//        optional static constexpr bool NewShards = true;                             the tablets have to learn their database
//    or: static auto ForTablet(TStepContext&, const TMessageSeqNo&);                  a function: tablet id -> pair of kind and body
template <class TBody, TTxState::ETxState S = TTxState::ConfigureParts>
struct TProposeToColumnShards {
    static constexpr auto State = S;

    class TState : public TBase {
        static auto Bodies(TStepContext& step, const TMessageSeqNo& seqNo) {
            if constexpr (requires { TBody::ForTablet(step, seqNo); }) {
                return TBody::ForTablet(step, seqNo);
            } else {
                NKikimrTxColumnShard::TSchemaTxBody body;
                step.SS.FillSeqNo(body, seqNo);
                TBody::Fill(step, body);
                return [common = std::make_pair(NKikimrTxColumnShard::TX_KIND_SCHEMA, body.SerializeAsString())](ui64) { return common; };
            }
        }

    public:
        TState(TOperationId id, TTxState::ETxState next) : TBase("TProposeToColumnShards", id, next) {}

        using TBase::HandleReply;

        bool ProgressState(TOperationContext& context) override {
            TChanges changes(context, Id);
            TStepContext step(context, Id, changes);
            auto& tx = step.TxState;

            const auto seqNo = context.SS->StartRound(tx);
            const auto bodies = Bodies(step, seqNo);
            ui64 domainId = 0;
            if constexpr (requires { requires TBody::NewShards; }) {
                domainId = context.SS->ResolvePathIdForDomain(tx.TargetPathId).LocalPathId;
            }

            tx.ClearShardsInProgress();
            for (const auto& shard : tx.Shards) {
                const auto tabletId = context.SS->ShardInfos.at(shard.Idx).TabletID;
                const auto [kind, body] = bodies(ui64(tabletId));
                context.OnComplete.BindMsgToPipe(Id, tabletId, shard.Idx, new TEvColumnShard::TEvProposeTransaction(
                    kind, context.SS->TabletID(), context.Ctx.SelfID, ui64(Id.GetTxId()), body, seqNo,
                    context.SS->SelectProcessingParams(tx.TargetPathId), 0, domainId));
            }
            tx.UpdateShardsInProgress();
            changes.Commit();
            return false;
        }

        bool HandleReply(TEvColumnShard::TEvProposeTransactionResult::TPtr& ev, TOperationContext& context) override {
            return NTableState::CollectProposeTransactionResults(Id, ev, context);
        }
    };

    template <class TPart, TTxState::ETxState Next>
    static TSubOperationState::TPtr Make(TOperationId id) {
        static_assert(Next == TTxState::Propose, "the common collector always goes to Propose");
        return MakeHolder<TState>(id, Next);
    }
};

// Waits until all ColumnShards of the part have finished the planned transaction.
// Optional TExtra: static void Before(TStepContext&), next to the requests; static constexpr bool Repeats, see TAsk.
template <class TExtra>
struct TColumnShardCompletion {
    static constexpr bool Repeats = requires { requires TExtra::Repeats; };
    using TReply = TEvColumnShard::TEvNotifyTxCompletionResult;

    static void Before(TStepContext& c) {
        if constexpr (requires { TExtra::Before(c); }) {
            TExtra::Before(c);
        }
    }

    static THolder<IEventBase> Request(TStepContext& c, const TShardIdx&) {
        return MakeHolder<TEvColumnShard::TEvNotifyTxCompletion>(ui64(c.Id.GetTxId()));
    }

    static TTabletId From(const TReply& reply) {
        return TTabletId(reply.Record.GetOrigin());
    }

    static EReply OnReply(TStepContext&, const TShardIdx&, const TReply&) {
        return EReply::Done;
    }
};

template <class TExtra = void>
using TWaitColumnShards = TAsk<TTxState::ProposedWaitParts, TColumnShardCompletion<TExtra>>;

enum class EPlan {
    PathOnly,  // the coordinator is told about the path
    WithShards // the tablets of the part take part in the transaction
};

// Waits for all parts, proposes to the coordinator, applies the part at the plan step.
template <EPlan P = EPlan::PathOnly, TTxState::ETxState S = TTxState::Propose>
struct TPlan {
    static constexpr auto State = S;

    template <class TPart>
    class TState : public TBase {
    public:
        TState(TOperationId id, TTxState::ETxState next) : TBase("TPlan", id, next) {}

        using TBase::HandleReply;

        bool ProgressState(TOperationContext& context) override {
            const auto* tx = context.SS->FindTx(Id);
            Y_ABORT_UNLESS(tx);
            if constexpr (P == EPlan::WithShards) {
                TSet<TTabletId> tablets;
                for (const auto& shard : tx->Shards) {
                    tablets.insert(context.SS->ShardInfos.at(shard.Idx).TabletID);
                }
                context.OnComplete.ProposeToCoordinator(Id, tx->TargetPathId, tx->MinStep, tablets);
            } else {
                context.OnComplete.ProposeToCoordinator(Id, tx->TargetPathId, TStepId(0));
            }
            return false;
        }

        // A DataShard can report before the plan step gets here.
        bool HandleReply(TEvDataShard::TEvSchemaChanged::TPtr& ev, TOperationContext& context) override {
            NTableState::CollectSchemaChanged(Id, ev, context);
            return false;
        }

        bool HandleReply(TEvColumnShard::TEvNotifyTxCompletionResult::TPtr& ev, TOperationContext& context) override {
            NTableState::CollectSchemaChanged(Id, ev, context);
            return false;
        }

        bool HandleReply(TEvPrivate::TEvOperationPlan::TPtr& ev, TOperationContext& context) override {
            if (!context.SS->FindTx(Id)) {
                return false;
            }
            TChanges changes(context, Id);
            TStepContext step(context, Id, changes, TStepId(ev->Get()->StepId));
            TPart::PlanStep(step);
            changes.Commit();
            return GoNext(context);
        }
    };

    template <class TPart, TTxState::ETxState Next>
    static TSubOperationState::TPtr Make(TOperationId id) {
        return MakeHolder<TState<TPart>>(id, Next);
    }
};

// The name of the source path has a new owner: waits until the scheme board has the new one.
struct TWaitPublication {
    static constexpr auto State = TTxState::WaitShadowPathPublication;

    class TState : public TBase {
        TPathId Active;

    public:
        TState(TOperationId id, TTxState::ETxState next) : TBase("TWaitPublication", id, next) {}

        using TBase::HandleReply;

        bool ProgressState(TOperationContext& context) override {
            const auto* tx = context.SS->FindTx(Id);
            Y_ABORT_UNLESS(tx);
            context.OnComplete.RouteByTabletsFromOperation(Id); // DataShards can report already here

            const auto old = TPath::Init(tx->SourcePathId ? tx->SourcePathId : tx->TargetPathId, context.SS);
            if (old.IsActive()) {
                return GoNext(context);
            }
            const auto active = TPath::Resolve(old.PathString(), context.SS);
            Y_ABORT_UNLESS(active.IsResolved() && active != old);
            Active = active->PathId;
            context.OnComplete.PublishAndWaitPublication(Id, Active);
            return false;
        }

        bool HandleReply(TEvDataShard::TEvSchemaChanged::TPtr& ev, TOperationContext& context) override {
            NTableState::CollectSchemaChanged(Id, ev, context);
            return false;
        }

        bool HandleReply(TEvColumnShard::TEvNotifyTxCompletionResult::TPtr& ev, TOperationContext& context) override {
            NTableState::CollectSchemaChanged(Id, ev, context);
            return false;
        }

        bool HandleReply(TEvPrivate::TEvCompletePublication::TPtr& ev, TOperationContext& context) override {
            Y_ABORT_UNLESS(Active == ev->Get()->PathId);
            return GoNext(context);
        }
    };

    template <class TPart, TTxState::ETxState Next>
    static TSubOperationState::TPtr Make(TOperationId id) {
        return MakeHolder<TState>(id, Next);
    }
};

// Waits until all other parts of the request are at the barrier or done.
// Optional TAction: static void Run(TStepContext&), when the barrier opens.
template <TTxState::ETxState S, TStringBuf const& BarrierName, class TAction = void>
struct TBarrier {
    static constexpr auto State = S;

    class TState : public TBase {
    public:
        TState(TOperationId id, TTxState::ETxState next) : TBase("TBarrier", id, next) {}

        using TBase::HandleReply;

        // DataShards can report before the step that waits for them.
        bool HandleReply(TEvDataShard::TEvSchemaChanged::TPtr& ev, TOperationContext& context) override {
            if (Next == TTxState::ProposedWaitParts) {
                NTableState::CollectSchemaChanged(Id, ev, context);
            }
            return false;
        }

        bool ProgressState(TOperationContext& context) override {
            if (Next == TTxState::ProposedWaitParts) {
                context.OnComplete.RouteByTabletsFromOperation(Id);
            }
            context.OnComplete.Barrier(Id, TString(BarrierName));
            return false;
        }

        bool HandleReply(TEvPrivate::TEvCompleteBarrier::TPtr&, TOperationContext& context) override {
            if constexpr (!std::is_void_v<TAction>) {
                TChanges changes(context, Id);
                TStepContext step(context, Id, changes);
                TAction::Run(step);
                changes.Commit();
            }
            return GoNext(context);
        }
    };

    template <class TPart, TTxState::ETxState Next>
    static TSubOperationState::TPtr Make(TOperationId id) {
        return MakeHolder<TState>(id, Next);
    }
};

// Parts that drop or rename paths meet here: a rename can have a new owner for the name.
inline constexpr TStringBuf RenamePathBarrier = "RenamePathBarrier";

// The plan step of a drop only stores its number, the path goes away at the barrier.
struct TDropAtBarrier {
    static constexpr auto State = TTxState::DeletePathBarrier;

    template <class TPart>
    struct TApply {
        static void Run(TStepContext& c) {
            if (!c.Target->Dropped()) { // old releases dropped the path earlier
                TStepContext planned(c.Operation, c.Id, c.Changes, c.TxState.PlanStep);
                TPart::Effect(planned);
            }
        }
    };

    template <class TPart, TTxState::ETxState Next>
    static TSubOperationState::TPtr Make(TOperationId id) {
        return TBarrier<State, RenamePathBarrier, TApply<TPart>>::template Make<TPart, Next>(id);
    }
};

} // namespace NStep

// The steps of a part in their order. A step goes to the one after it.
template <class... TSteps>
struct TChain {
    static constexpr std::array<TTxState::ETxState, sizeof...(TSteps)> States{TSteps::State...};

    static constexpr bool Valid() {
        for (size_t i = 0; i < States.size(); ++i) {
            for (size_t j = i + 1; j < States.size(); ++j) {
                if (States[i] == States[j]) {
                    return false;
                }
            }
        }
        return States.size() > 0;
    }

    static_assert(Valid(), "a state is stored by its number: it can be in the chain only once");

    static constexpr auto First = States[0];

    template <class TStep>
    static constexpr bool Has = (std::is_same_v<TStep, TSteps> || ...);

    // Old releases stored Waiting for a part that had not begun.
    static constexpr TTxState::ETxState Runs(TTxState::ETxState stored) {
        return stored == TTxState::Waiting ? First : stored;
    }

    static constexpr TTxState::ETxState Next(TTxState::ETxState state) {
        for (size_t i = 0; i + 1 < States.size(); ++i) {
            if (States[i] == Runs(state)) {
                return States[i + 1];
            }
        }
        return TTxState::Invalid;
    }

    template <class TPart>
    static TSubOperationState::TPtr Make(TTxState::ETxState state, TOperationId id) {
        TSubOperationState::TPtr result;
        const auto make = [&]<class TStep>() {
            if (TStep::State == Runs(state)) {
                result = TStep::template Make<TPart, Next(TStep::State)>(id);
            }
        };
        (make.template operator()<TSteps>(), ...);
        return result;
    }
};

} // namespace NKikimr::NSchemeShard::NDecl
