#pragma once

#include "changes.h"

#include <ydb/core/tx/schemeshard/schemeshard__operation_common.h>

#include <variant>

namespace NKikimr::NSchemeShard::NDecl {

enum class EKind {
    Create,
    Alter,
    Drop,
    Own, // the part finds its paths, creates its transaction and applies its plan step itself
};

struct TPartDesc {
    const char* Name;
    TTxState::ETxType Type;
    EKind Kind;
    TPathElement::EPathType Target = TPathElement::EPathType::EPathTypeInvalid;
    bool Quiet = false; // Create and Drop: Propose publishes nothing, the plan step does
    bool ParentElsewhere = false; // another part of the request changes the parent and publishes it
};

struct TRefusal {
    NKikimrScheme::EStatus Status;
    TString Reason;
    TPathId PathId = InvalidPathId; // told to the client, for example when the object is there already
    TTxId DropTxId = InvalidTxId; // told to the client by a planner: the object is being dropped already
    TTxId CreateTxId = InvalidTxId; // told to the client: it can wait for the end of the creation

    static TRefusal From(const TPath::TChecker& checks) {
        return {checks.GetStatus(), checks.GetError(), InvalidPathId, InvalidTxId};
    }
};

// A request that an operation in flight fulfils: the client waits for that one.
struct TJoined {
    TOperationId Operation;
    TString Reason;
};

// What Check has parsed goes to Apply. A part without such data uses TNothing.
struct TNothing {};

template <class T = TNothing>
using TChecked = std::variant<T, TRefusal>;

// Reads. Raw() is for helpers that take a mutable pointer and do not write.
struct TCheckContext {
    const TSchemeShard& SS;
    const TOperationId Id;
    const TTxTransaction& Tx;
    const TString& Owner;
    const NACLib::TUserToken* const UserToken;
    const bool IsAllowedPrivateTables; // the request has more than one part
    const TActorContext& Ctx;
    TOperationContext& Operation; // for shared helpers of the old code
    TPath Parent;
    TPath Target;

    TCheckContext(TProposeContext& context, TOperationId id, const TTxTransaction& tx, const TString& owner)
        : SS(*context.SS)
        , Id(id)
        , Tx(tx)
        , Owner(owner)
        , UserToken(context.UserToken.Get())
        , IsAllowedPrivateTables(context.IsAllowedPrivateTables)
        , Ctx(context.Ctx)
        , Operation(context)
        , Parent(context.SS)
        , Target(context.SS)
        , MutableSS(context.SS)
    {
    }

    TPath Resolve(const TString& path) const { return TPath::Resolve(path, MutableSS); }
    TPath Resolve(const TPathId& id) const { return TPath::Init(id, MutableSS); }
    TSchemeShard* Raw() const { return MutableSS; }

    // The local id wins over the name.
    void ResolveTarget(bool hasId, ui64 localId, const TString& name) {
        Target = hasId ? Resolve(SS.MakeLocalId(TLocalPathId(localId))) : Resolve(Tx.GetWorkingDir()).Dive(name);
        if (Target.IsResolved() && !Target.Base()->IsRoot()) {
            Parent = Target.Parent();
        }
    }

private:
    TSchemeShard* const MutableSS;
};

// Writes and cannot refuse.
struct TApplyContext {
    TSchemeShard& SS;
    const TOperationId Id;
    const TTxTransaction& Tx;
    const TString& Owner;
    const TActorContext& Ctx;
    TPath Parent;
    TPath Target; // exists: the core has created it for EKind::Create
    TChanges& Changes;
    TTxState* TxState = nullptr; // set by the core, or by CreateTx of an own part
    TPathId ResultPathId;
    TSideEffects& OnComplete;
    TProposeContext& Propose; // for shared helpers of the old code

    const TPathId& PathId() const { return Target.Base()->PathId; }

    TTxState& CreateTx(TTxState::ETxType type, const TPathId& target, const TPathId& source = InvalidPathId) {
        TxState = &Changes.CreateTx(type, target, source);
        return *TxState;
    }
};

// A step has no request: after a restart there is none.
struct TStepContext {
    TSchemeShard& SS;
    const TOperationId Id;
    TTxState& TxState;
    TPath Target;
    TChanges& Changes;
    const TStepId Step; // plan step, zero in other steps
    TOperationContext& Operation;
    const TActorContext& Ctx;

    TStepContext(TOperationContext& context, TOperationId id, TChanges& changes, TStepId step = TStepId(0))
        : SS(*context.SS)
        , Id(id)
        , TxState(*context.SS->FindTx(id))
        , Target(TPath::Init(TxState.TargetPathId, context.SS))
        , Changes(changes)
        , Step(step)
        , Operation(context)
        , Ctx(context.Ctx)
    {
    }

    const TPathId& PathId() const { return TxState.TargetPathId; }
    const TPathId& ParentPathId() const { return Target.Base()->ParentPathId; }
};

} // namespace NKikimr::NSchemeShard::NDecl
