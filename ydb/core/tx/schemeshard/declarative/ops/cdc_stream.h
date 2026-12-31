#pragma once

#include <ydb/core/tx/schemeshard/declarative/part.h>
#include <ydb/core/tx/schemeshard/schemeshard_cdc_stream_common.h>

// Rules that the parts and the planners of changefeeds share.
namespace NKikimr::NSchemeShard::NDecl {

TCdcStreamAccess GetStreamAccess(const TTxTransaction& tx);

void CheckStreamTableExists(const TPath::TChecker& checks);
void CheckTablePathName(const TPath::TChecker& checks, const TPath& table);

// The table can change its streams now. A table that gives data to an incremental restore can too.
void CheckStreamTable(const TPath::TChecker& checks, const TPath& table);

void CheckStreamExists(const TPath::TChecker& checks);
void CheckNewStreamPath(const TPath::TChecker& checks, const TPath& stream, bool acceptExisted, const NACLib::TUserToken* userToken);

} // namespace NKikimr::NSchemeShard::NDecl
