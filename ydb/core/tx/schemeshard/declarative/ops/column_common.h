#pragma once

#include <ydb/core/tx/schemeshard/declarative/declared.h>
#include <ydb/core/tx/schemeshard/olap/common/common.h>
#include <ydb/core/tx/schemeshard/olap/operations/checks.h>

namespace NKikimr::NSchemeShard::NDecl {

// The last error of a parser wins, as in the answer to the client.
class TParseErrors : public IErrorCollector {
    TRefusal Error{NKikimrScheme::StatusSchemeError, "unknown error"};

public:
    void AddError(const TEvSchemeShard::EStatus& status, const TString& message) override { Error = {status, message}; }
    void AddError(const TString& message) override { AddError(NKikimrScheme::StatusSchemeError, message); }

    const TRefusal& Refusal() const { return Error; }
};

struct TParentIsDirectory {
    static void ParentRule(const TCheckContext&, const TPath::TChecker& checks) {
        checks
            .NotUnderDomainUpgrade()
            .IsAtLocalSchemeShard()
            .IsResolved()
            .NotDeleted()
            .NotUnderDeleting()
            .IsCommonSensePath()
            .IsLikeDirectory();
    }
};

struct TParentOfDropped {
    static void ParentRule(const TCheckContext&, const TPath::TChecker& checks) {
        checks
            .NotEmpty()
            .IsResolved()
            .NotDeleted()
            .IsLikeDirectory()
            .IsCommonSensePath()
            .NotUnderDeleting();
    }
};

} // namespace NKikimr::NSchemeShard::NDecl
