#pragma once

#include <ydb/core/tx/schemeshard/declarative/plan.h>
#include <ydb/core/tx/schemeshard/schemeshard_cdc_stream_common.h>

// Pieces of the changefeed requests that continuous backup uses too.
namespace NKikimr::NSchemeShard::NDecl {

struct TStreamAtTable {
    TPath Table;
    TPath Stream;
};

using TFoundStream = std::variant<TStreamAtTable, TRefusal>;

inline bool IsContinuousBackupStream(const TString& name) {
    return name.EndsWith("_continuousBackupImpl");
}

TFoundStream FindNewStream(const TPlanContext& c, const TPath& workingDir, const TString& table, const TString& stream,
    bool acceptExisted, const TCdcStreamAccess& access = {}, bool isAsyncReplication = false);
TFoundStream FindStreamToAlter(const TPath& workingDir, const TString& table, const TString& stream);
TFoundStream FindStreamToDrop(const TPath& workingDir, const TString& table, const TString& stream);

std::optional<TRefusal> CheckApplyIfAndLocks(const TPlanContext& c, const TPath& table);

TVector<TString> GetTableBoundaries(const TTableInfo& table);

void PlanCreateStream(TRequestPlan& plan, TTxId txId, const NKikimrSchemeOp::TCreateCdcStream& op, const TPath& workingDir,
    const TPath& table, bool acceptExisted, bool initialScan, const TCdcStreamAccess& access = {});
void PlanStreamTopic(TRequestPlan& plan, const NKikimrSchemeOp::TCreateCdcStream& op, const TPath& stream,
    const TTableInfo& table, const TVector<TString>& boundaries, bool acceptExisted);
void PlanAlterStream(TRequestPlan& plan, const NKikimrSchemeOp::TAlterCdcStream& op, const TPath& workingDir, const TPath& table);
void PlanRotateStream(TRequestPlan& plan, const NKikimrSchemeOp::TRotateCdcStream& op, const TPath& workingDir, const TPath& table);
void PlanDropStreams(TRequestPlan& plan, const TPlanContext& c, const NKikimrSchemeOp::TDropCdcStream& op, const TPath& workingDir,
    const TPath& table, const TVector<TPath>& streams, TTxId lock = InvalidTxId);

} // namespace NKikimr::NSchemeShard::NDecl
