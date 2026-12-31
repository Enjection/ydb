#pragma once

#include <ydb/core/tx/schemeshard/declarative/part.h>
#include <ydb/core/tx/schemeshard/schemeshard__backup_collection_common.h>

namespace NKikimr::NSchemeShard::NBackup {

// The newest full backup of a collection and the increments after it.
struct TBackupChain {
    TString Full;
    TVector<TString> Increments;
};

inline TBackupChain FindBackupChain(const TPath& collection) {
    TBackupChain chain;
    for (const auto& [name, _] : collection.Base()->GetChildren()) { // sorted by name, a name begins with the time
        if (name.EndsWith(FullBackupSuffix)) {
            chain = {.Full = name, .Increments = {}};
        } else if (name.EndsWith(IncrementalBackupSuffix)) {
            chain.Increments.push_back(name);
        }
    }
    return chain;
}

inline TString TrimmedName(TStringBuf dir, TStringBuf suffix) {
    dir.ChopSuffix(suffix);
    return TString(dir);
}

// For a request that works on a whole collection.
inline std::optional<NDecl::TRefusal> CheckCollection(const TPath& collection) {
    const auto checks = collection.Check();
    checks
        .NotEmpty()
        .NotUnderDomainUpgrade()
        .IsAtLocalSchemeShard()
        .IsResolved()
        .NotDeleted()
        .NotUnderDeleting()
        .NotUnderOperation()
        .IsBackupCollection();
    return checks ? std::nullopt : std::make_optional(NDecl::TRefusal::From(checks));
}

// Path of a table inside of each backup. Empty on error.
inline TString PathInBackup(const TPath& collection, const TString& table, TString& error) {
    std::pair<TString, TString> parts;
    return TrySplitPathByDb(table, collection.GetDomainPathString(), parts, error) ? parts.second : TString();
}

} // namespace NKikimr::NSchemeShard::NBackup
