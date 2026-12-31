#pragma once

#include <ydb/core/tx/schemeshard/declarative/rules.h>

// Common rules of external tables and external data sources.
namespace NKikimr::NSchemeShard::NDecl {

constexpr ui64 MaxExternalFieldSize = 1000;
constexpr ui64 MaxExternalContentSize = 2_MB;

inline TString TooLong(TStringBuf what, ui64 size, ui64 limit) {
    if (size <= limit) {
        return {};
    }
    return TStringBuilder() << "Maximum " << what << " must be less or equal equal to " << limit << " but got " << size;
}

inline std::optional<TRefusal> CheckExternalAllowed(const TCheckContext& c) {
    if (c.SS.IsServerlessDomain(c.Resolve(c.SS.RootPathId())) && !c.SS.EnableExternalDataSourcesOnServerless) {
        return TRefusal{NKikimrScheme::StatusPreconditionFailed,
            "External data sources are disabled for serverless domains. Please contact your system administrator to enable it"};
    }
    return std::nullopt;
}

// The new value is in force from Propose.
inline void PublishReplaced(TApplyContext& c) {
    c.Changes.ChildrenChanged(c.Parent->PathId);
    c.Changes.Publish(c.PathId());
}

inline TPlanned PlanExternal(const TPlanContext& c, const TString& name, const TCreateOrReplace& desc) {
    if (c.Tx.GetReplaceIfExists() && !c.SS.EnableReplaceIfExistsForExternalEntities) {
        return TRefusal{NKikimrScheme::StatusPreconditionFailed, TStringBuilder() << "Invalid " << desc.Request
            << " request: Unsupported: feature flag EnableReplaceIfExistsForExternalEntities is off"};
    }
    return PlanCreateOrReplace(c, name, desc);
}

} // namespace NKikimr::NSchemeShard::NDecl
