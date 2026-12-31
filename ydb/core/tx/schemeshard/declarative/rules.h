#pragma once

#include "plan.h"

namespace NKikimr::NSchemeShard::NDecl {

// A directory that is in use and can get new objects.
inline void CheckDirectory(const TPath::TChecker& checks) {
    checks
        .NotUnderDomainUpgrade()
        .IsAtLocalSchemeShard()
        .IsResolved()
        .NotDeleted()
        .NotUnderDeleting()
        .IsCommonSensePath()
        .IsLikeDirectory();
}

// The name of a new object is free, or an object of these types is there already.
inline void CheckNewName(const TCheckContext& c, const TPath::TChecker& checks,
    const TSet<TPathElement::EPathType>& types, bool acceptExisting)
{
    checks.IsAtLocalSchemeShard();
    if (c.Target.IsResolved()) {
        checks
            .NotUnderDeleting()
            .FailOnExist(types, acceptExisting);
    } else {
        checks
            .NotEmpty()
            .NotResolved();
    }
}

struct TCreateOrReplace {
    using TFactory = ISubOperation::TPtr (*)(TOperationId, const TTxTransaction&);

    TStringBuf Request; // for the text of a refusal
    TFactory Create;
    TFactory Alter;
    bool AllowInTempDir = false;
};

// CREATE OR REPLACE is an alter when the object is there.
inline TPlanned PlanCreateOrReplace(const TPlanContext& c, const TString& name, const TCreateOrReplace& desc) {
    const auto parent = c.Resolve(c.Tx.GetWorkingDir());
    {
        const auto checks = parent.Check();
        CheckDirectory(checks);
        if (!desc.AllowInTempDir) {
            checks.FailOnRestrictedCreateInTempZone();
        }
        if (!checks) {
            return TRefusal{checks.GetStatus(), TStringBuilder() << "Invalid " << desc.Request << " request: " << checks.GetError()};
        }
    }
    const auto target = parent.Child(name);
    const bool replace = c.Tx.GetReplaceIfExists() && target.Check().IsResolved().NotDeleted().NotUnderDeleting();

    TRequestPlan plan;
    plan.Add(replace ? desc.Alter : desc.Create, c.Tx);
    return plan;
}

} // namespace NKikimr::NSchemeShard::NDecl
