#pragma once

#include <ydb/core/tx/schemeshard/declarative/plan.h>

namespace NKikimr::NSchemeShard::NDecl {

struct TDropRules {
    bool Internal = false;
    const NKikimrSchemeOp::TLockGuard* Guard = nullptr; // for the locked objects
};

// Parts that drop the object and all that is inside, parents first.
std::optional<TRefusal> PlanDrop(TRequestPlan& plan, const TPath& path, const TDropRules& rules = {});
std::optional<TRefusal> PlanDropChildren(TRequestPlan& plan, const TPath& path, const TDropRules& rules = {});

} // namespace NKikimr::NSchemeShard::NDecl
