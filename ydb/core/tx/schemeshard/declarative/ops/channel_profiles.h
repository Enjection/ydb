#pragma once

#include <ydb/core/tx/schemeshard/declarative/part.h>

#include <ydb/core/mind/hive/hive.h>

// Explicit channel profiles, the same for block store volumes and file stores.
namespace NKikimr::NSchemeShard::NDecl {

inline TRefusal BadParameter(const TString& reason) {
    return {NKikimrScheme::StatusInvalidParameter, reason};
}

inline void SetChannelsParams(const google::protobuf::RepeatedPtrField<NKikimrBlockStore::TChannelProfile>& profiles, TChannelsBindings& channels) {
    TSchemeShard::SetNbsChannelsParams(profiles, channels);
}

inline void SetChannelsParams(const google::protobuf::RepeatedPtrField<NKikimrFileStore::TChannelProfile>& profiles, TChannelsBindings& channels) {
    TSchemeShard::SetNfsChannelsParams(profiles, channels);
}

template <class TProfiles>
bool BindProfiles(const TCheckContext& c, const TProfiles& profiles, TChannelsBindings& channels) {
    TVector<TStringBuf> poolKinds(Reserve(profiles.size()));
    for (const auto& profile : profiles) {
        poolKinds.push_back(profile.GetPoolKind());
    }
    if (!c.SS.ResolveChannelsByPoolKinds(poolKinds, c.Target.GetPathIdForDomain(), channels)) {
        return false;
    }
    SetChannelsParams(profiles, channels);
    return true;
}

template <class TProfiles>
std::optional<TRefusal> CheckProfileCount(const TProfiles& profiles) {
    if (profiles.empty() || ui32(profiles.size()) > NHive::MAX_TABLET_CHANNELS) {
        return BadParameter(Sprintf("Wrong number of channels %u , should be [1 .. %lu]", ui32(profiles.size()), NHive::MAX_TABLET_CHANNELS));
    }
    return std::nullopt;
}

// Existing channels stay. Other parameters than the pool kind can change.
template <class TConfig>
std::optional<TRefusal> CheckProfileChange(const TConfig& old, const TConfig& alter) {
    const auto& was = old.GetExplicitChannelProfiles();
    const auto& wanted = alter.GetExplicitChannelProfiles();
    if (wanted.empty()) {
        return std::nullopt;
    }
    if (auto refusal = CheckProfileCount(wanted)) {
        return refusal;
    }
    if (wanted.size() < was.size()) {
        return BadParameter("Cannot reduce the number of channel profiles");
    }
    for (int i = 0; i < was.size() && !alter.GetPoolKindChangeAllowed(); ++i) {
        if (was[i].GetPoolKind() != wanted[i].GetPoolKind()) {
            return BadParameter(TStringBuilder() << "Cannot change PoolKind for channel " << i
                << ", " << was[i].GetPoolKind() << " -> " << wanted[i].GetPoolKind());
        }
    }
    return std::nullopt;
}

} // namespace NKikimr::NSchemeShard::NDecl
