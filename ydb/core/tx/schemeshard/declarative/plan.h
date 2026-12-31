#pragma once

#include "part.h"

#include <ydb/core/tx/schemeshard/schemeshard__operation.h>

namespace NKikimr::NSchemeShard::NDecl {

struct TPlanContext {
    const TSchemeShard& SS;
    const TOperationId Id;
    const TTxTransaction& Tx;
    const TActorContext& Ctx;
    TOperationContext& Operation; // for shared helpers of the old code

    TPath Resolve(const TString& path) const { return TPath::Resolve(path, Operation.SS); }
    TPath Resolve(const TPathId& id) const { return TPath::Init(id, Operation.SS); }
    TSchemeShard* Raw() const { return Operation.SS; }
};

// The list of parts of one request. The number of a part is its place in the list.
class TRequestPlan {
    using TAppend = std::function<void(TVector<ISubOperation::TPtr>&, TOperationId)>;
    using TTryAppend = std::function<bool(TVector<ISubOperation::TPtr>&, TOperationId)>;
    TVector<TTryAppend> Parts;

public:
    template <class TFactory, class... TArgs>
    TRequestPlan& Add(TFactory factory, TTxTransaction tx, TArgs... args) {
        Parts.push_back([=](TVector<ISubOperation::TPtr>& result, TOperationId id) {
            result.push_back(factory(NextPartId(id, result), tx, args...));
            return true;
        });
        return *this;
    }

    // Parts that an old helper appends to the list itself.
    TRequestPlan& Append(TAppend append) {
        Parts.push_back([append = std::move(append)](TVector<ISubOperation::TPtr>& result, TOperationId id) {
            append(result, id);
            return true;
        });
        return *this;
    }

    // The same for an old helper that can refuse: it leaves only its reject in the list and returns false.
    TRequestPlan& TryAppend(TTryAppend append) {
        Parts.push_back(std::move(append));
        return *this;
    }

    TRequestPlan& Include(TRequestPlan other) {
        for (auto& part : other.Parts) {
            Parts.push_back(std::move(part));
        }
        return *this;
    }

    bool Empty() const { return Parts.empty(); }

    // Returns false if an old helper refused.
    bool BuildInto(TVector<ISubOperation::TPtr>& result, TOperationId id) const {
        for (const auto& append : Parts) {
            if (!append(result, id)) {
                return false;
            }
        }
        return true;
    }

    TVector<ISubOperation::TPtr> Build(TOperationId id) const {
        TVector<ISubOperation::TPtr> result;
        BuildInto(result, id);
        return result;
    }
};

using TPlanned = std::variant<TRequestPlan, TRefusal>;

inline TVector<ISubOperation::TPtr> BuildParts(TPlanned planned, TOperationId id) {
    if (const auto* refusal = std::get_if<TRefusal>(&planned)) {
        auto response = MakeHolder<TProposeResponse>(NKikimrScheme::StatusAccepted, 0, 0);
        response->SetError(refusal->Status, refusal->Reason);
        if (refusal->PathId) {
            response->SetPathId(refusal->PathId.LocalPathId);
        }
        if (refusal->DropTxId) {
            response->SetPathDropTxId(ui64(refusal->DropTxId));
        }
        if (refusal->CreateTxId) {
            response->SetPathCreateTxId(ui64(refusal->CreateTxId));
        }
        return {CreateReject(id, std::move(response))};
    }
    return std::get<TRequestPlan>(planned).Build(id);
}

// For planners that add the parts of several requests to one list.
inline bool BuildPartsInto(TPlanned planned, TOperationId id, TVector<ISubOperation::TPtr>& result) {
    if (std::holds_alternative<TRefusal>(planned)) {
        result = BuildParts(std::move(planned), id);
        return false;
    }
    return std::get<TRequestPlan>(planned).BuildInto(result, id);
}

} // namespace NKikimr::NSchemeShard::NDecl

// Names an overloaded factory for TRequestPlan::Add.
#define DECL_PART(FACTORY) [](auto&&... args) { return FACTORY(std::forward<decltype(args)>(args)...); }

// PLANNER: TPlanned PLANNER(const TPlanContext&)
#define DECL_PLANNER(FACTORY, PLANNER)                                                                   \
    TVector<ISubOperation::TPtr> FACTORY(TOperationId id, const TTxTransaction& tx, TOperationContext& context) { \
        return NDecl::BuildParts(PLANNER({*context.SS, id, tx, context.Ctx, context}), id);              \
    }
