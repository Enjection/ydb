#include "cdc_stream.h"

#include <ydb/core/tx/schemeshard/declarative/declared.h>
#include <ydb/core/tx/schemeshard/schemeshard__operation_create_cdc_stream.h>
#include <ydb/core/tx/schemeshard/schemeshard_private.h>

#include <ydb/core/base/appdata.h>
#include <ydb/core/tx/datashard/datashard.h>

namespace NKikimr::NSchemeShard {

namespace NDecl {

TCdcStreamAccess GetStreamAccess(const TTxTransaction& tx) {
    TCdcStreamAccess access{
        .Internal = tx.GetInternal(),
        .Disabled = tx.GetCreateCdcStream().GetStreamDescription().GetState() == NKikimrSchemeOp::ECdcStreamStateDisabled,
    };
    if (tx.HasExpectedReplicationOwnerPathId()) {
        access.ExpectedOwner = TPathId::FromProto(tx.GetExpectedReplicationOwnerPathId());
    }
    return access;
}

void CheckStreamTableExists(const TPath::TChecker& checks) {
    checks
        .NotEmpty()
        .NotUnderDomainUpgrade()
        .IsAtLocalSchemeShard()
        .IsResolved()
        .NotDeleted()
        .IsTable();
}

void CheckTablePathName(const TPath::TChecker& checks, const TPath& table) {
    if (checks && !table.IsInsideTableIndexPath()) {
        checks.IsCommonSensePath();
    }
}

void CheckStreamTable(const TPath::TChecker& checks, const TPath& table) {
    CheckStreamTableExists(checks);
    checks
        .NotAsyncReplicaTable()
        .NotUnderDeleting();
    if (checks && !table.IsUnderOutgoingIncrementalRestore()) {
        checks.NotUnderOperation();
    }
    CheckTablePathName(checks, table);
}

void CheckStreamExists(const TPath::TChecker& checks) {
    checks
        .NotEmpty()
        .NotUnderDomainUpgrade()
        .IsAtLocalSchemeShard()
        .IsResolved()
        .NotDeleted()
        .IsCdcStream();
}

void CheckNewStreamPath(const TPath::TChecker& checks, const TPath& stream, bool acceptExisted, const NACLib::TUserToken* userToken) {
    checks.IsAtLocalSchemeShard();
    if (stream.IsResolved()) {
        checks
            .NotUnderDeleting()
            .FailOnExist(TPathElement::EPathType::EPathTypeCdcStream, acceptExisted);
    } else {
        checks
            .NotEmpty()
            .NotResolved();
    }
    if (checks) {
        checks
            .IsValidLeafName(userToken)
            .PathsLimit()
            .DirChildrenLimit();
    }
}

} // namespace NDecl

namespace {

using namespace NDecl;
using enum NKikimrScheme::EStatus;

// The stream itself.

std::optional<TRefusal> CheckSettings(const TCheckContext& c, const NKikimrSchemeOp::TCdcStreamDescription& desc) {
    using namespace NKikimrSchemeOp;
    const auto invalid = [](const TString& reason) { return TRefusal{StatusInvalidParameter, reason}; };
    const auto& flags = AppData()->FeatureFlags;
    const auto format = desc.GetFormat();
    const bool ownFormat = format == ECdcStreamFormatProto || format == ECdcStreamFormatJson;

    switch (desc.GetMode()) {
    case ECdcStreamModeKeysOnly:
    case ECdcStreamModeNewImage:
    case ECdcStreamModeOldImage:
    case ECdcStreamModeNewAndOldImages:
    case ECdcStreamModeRestoreIncrBackup:
        break;
    case ECdcStreamModeUpdate:
        if (format == ECdcStreamFormatDynamoDBStreamsJson) {
            return invalid("DYNAMODB_STREAMS_JSON format incompatible with specified stream mode");
        }
        if (format == ECdcStreamFormatDebeziumJson) {
            return invalid("DEBEZIUM_JSON format incompatible with specified stream mode");
        }
        break;
    default:
        return invalid(TStringBuilder() << "Invalid stream mode: " << static_cast<ui32>(desc.GetMode()));
    }

    switch (format) {
    case ECdcStreamFormatProto:
    case ECdcStreamFormatJson:
        break;
    case ECdcStreamFormatDynamoDBStreamsJson:
        if (!flags.GetEnableChangefeedDynamoDBStreamsFormat()) {
            return TRefusal{StatusPreconditionFailed, "DYNAMODB_STREAMS_JSON format is not supported yet"};
        }
        if (c.Parent->DocumentApiVersion < 1) {
            return invalid("DYNAMODB_STREAMS_JSON format incompatible with non-document table");
        }
        break;
    case ECdcStreamFormatDebeziumJson:
        if (!flags.GetEnableChangefeedDebeziumJsonFormat()) {
            return TRefusal{StatusPreconditionFailed, "DEBEZIUM_JSON format is not supported yet"};
        }
        break;
    default:
        return invalid(TStringBuilder() << "Invalid stream format: " << static_cast<ui32>(format));
    }

    switch (desc.GetCompression()) {
    case ECdcStreamCompressionNone:
        if (desc.HasCompressionLevel()) {
            return invalid("COMPRESSION_LEVEL requires ZSTD compression");
        }
        break;
    case ECdcStreamCompressionZstd:
        if (format == ECdcStreamFormatProto) {
            return invalid("ZSTD compression is supported only for JSON changefeed formats");
        }
        if (desc.HasCompressionLevel() && (desc.GetCompressionLevel() < 1 || desc.GetCompressionLevel() > 22)) {
            return invalid("ZSTD compression level must be in range [1, 22]");
        }
        break;
    default:
        return invalid(TStringBuilder() << "Invalid compression codec: " << static_cast<ui32>(desc.GetCompression()));
    }

    if (desc.HasPartitioningMode()) {
        return TRefusal{StatusPreconditionFailed, "PartitioningMode is assigned by SchemeShard and cannot be set in a request"};
    }
    if (desc.GetAwsRegion() && format != ECdcStreamFormatDynamoDBStreamsJson) {
        return invalid("AWS_REGION option incompatible with specified stream format");
    }
    if (desc.GetVirtualTimestamps() && !ownFormat) {
        return invalid("VIRTUAL_TIMESTAMPS incompatible with specified stream format");
    }
    if (desc.GetResolvedTimestampsIntervalMs() && !ownFormat) {
        return invalid("RESOLVED_TIMESTAMPS incompatible with specified stream format");
    }
    if (desc.GetSchemaChanges()) {
        if (format != ECdcStreamFormatJson) {
            return invalid("SCHEMA_CHANGES incompatible with specified stream format");
        }
        for (const auto& family : c.SS.Tables.at(c.Parent->PathId)->PartitionConfig().GetColumnFamilies()) {
            if (family.GetId() != 0 && family.GetName().empty()) {
                return invalid("SCHEMA_CHANGES requires names for non-default column families");
            }
        }
    }
    return std::nullopt;
}

struct TNewStream {
    TCdcStreamInfo::TPtr Info;
    TUserAttributes::TPtr Attrs;
};

TChecked<TNewStream> CheckNewStream(const TCheckContext& c, const NKikimrSchemeOp::TCreateCdcStream& op) {
    const auto& desc = op.GetStreamDescription();
    if (auto refusal = CheckSettings(c, desc)) {
        return *refusal;
    }

    const auto tableId = c.Parent->PathId;
    TString error;
    if (!c.SS.CheckLocks(tableId, c.Tx, error)) {
        return TRefusal{StatusMultipleModifications, error};
    }

    TNewStream stream{TCdcStreamInfo::Create(desc), new TUserAttributes(1)};
    if (!stream.Attrs->ApplyPatch(EUserAttributesOp::CreateChangefeed, desc.GetUserAttributes(), error)
        || !stream.Attrs->CheckLimits(error))
    {
        return TRefusal{StatusInvalidParameter, error};
    }

    const auto [mode, modeError] = NCdc::ChoosePartitioningMode(op, c.SS.Tables.at(tableId)->GetPartitions().size(),
        c.Parent.DomainInfo()->GetSchemeLimits().MaxShardsInPath, AppData()->FeatureFlags);
    if (!mode) {
        return TRefusal{StatusInvalidParameter, modeError};
    }
    stream.Info->AlterData->PartitioningMode = *mode;
    return stream;
}

TRefusal CannotSwitch(TCdcStreamInfo::EState from, TCdcStreamInfo::EState to) {
    return {StatusPreconditionFailed, TStringBuilder() << "Cannot switch state"
        << ": from# " << from
        << ", to# " << to};
}

struct TCreateStream {
    static constexpr TPartDesc Desc{
        .Name = "TNewCdcStream",
        .Type = TTxState::TxCreateCdcStream,
        .Kind = EKind::Create,
        .Target = NKikimrSchemeOp::EPathTypeCdcStream,
        .ParentElsewhere = true,
    };
    using TObject = TCdcStreamInfo;
    using TSteps = TChain<NStep::TPlan<>, NStep::TDone>;

    static TString Name(const TTxTransaction& tx) {
        return tx.GetCreateCdcStream().GetStreamDescription().GetName();
    }

    static void ParentRule(const TCheckContext& c, const TPath::TChecker& checks) {
        CheckStreamTableExists(checks);
        checks
            .NotBackupTable()
            .NotUnderDeleting()
            .CanCreateCdcStream(GetStreamAccess(c.Tx));
        CheckTablePathName(checks, c.Parent);
    }

    static void TargetRule(const TCheckContext& c, const TPath::TChecker& checks) {
        CheckNewStreamPath(checks, c.Target, !c.Tx.GetFailOnExist(), c.UserToken);
    }

    static TChecked<TNewStream> Check(const TCheckContext& c) {
        return CheckNewStream(c, c.Tx.GetCreateCdcStream());
    }

    static void NewPath(const TCheckContext&, TNewStream& stream, TNewPath& path) {
        path.UserAttrs = stream.Attrs;
    }

    static void Apply(TApplyContext& c, TNewStream& stream) {
        c.Changes.Create(c.PathId(), stream.Info);
        c.TxState->CdcPathId = c.PathId();
    }

    static void OnPlan(TStepContext& c) {
        c.Changes.Edit<TCdcStreamInfo>(c.PathId()).FinishAlter();
    }
};

struct TAlterStream {
    static constexpr TPartDesc Desc{
        .Name = "TAlterCdcStream",
        .Type = TTxState::TxAlterCdcStream,
        .Kind = EKind::Alter,
        .Target = NKikimrSchemeOp::EPathTypeCdcStream,
        .ParentElsewhere = true,
    };
    using TObject = TCdcStreamInfo;
    using TSteps = TChain<NStep::TPlan<>, NStep::TDone>;
    using EState = TCdcStreamInfo::EState;

    static TString Name(const TTxTransaction& tx) {
        return tx.GetAlterCdcStream().GetStreamName();
    }

    static void TargetRule(const TCheckContext&, const TPath::TChecker& checks) {
        CheckStreamExists(checks);
        checks.NotUnderDeleting();
    }

    static void ParentRule(const TCheckContext& c, const TPath::TChecker& checks) {
        CheckStreamTable(checks, c.Parent);
    }

    static TChecked<EState> Check(const TCheckContext& c) {
        const auto& op = c.Tx.GetAlterCdcStream();
        const auto now = c.SS.CdcStreams.at(c.Target->PathId)->State;
        const auto change = [&](EState from, EState to) -> TChecked<EState> {
            if (now != from) {
                return CannotSwitch(now, to);
            }
            return to;
        };
        switch (op.GetActionCase()) {
        case NKikimrSchemeOp::TAlterCdcStream::kDisable:
            return change(EState::ECdcStreamStateReady, EState::ECdcStreamStateDisabled);
        case NKikimrSchemeOp::TAlterCdcStream::kGetReady:
            return change(EState::ECdcStreamStateScan, EState::ECdcStreamStateReady);
        default:
            return TRefusal{StatusInvalidParameter, TStringBuilder() << "Unknown action: " << static_cast<ui32>(op.GetActionCase())};
        }
    }

    static void Apply(TApplyContext& c, EState& state) {
        c.Changes.Edit<TCdcStreamInfo>(c.PathId()).CreateNextVersion()->State = state;
    }

    static void OnPlan(TStepContext& c) {
        c.Changes.Edit<TCdcStreamInfo>(c.PathId()).FinishAlter();
    }
};

struct TDropStream {
    static constexpr TPartDesc Desc{
        .Name = "TDropCdcStream",
        .Type = TTxState::TxDropCdcStream,
        .Kind = EKind::Drop,
        .Target = NKikimrSchemeOp::EPathTypeCdcStream,
        .ParentElsewhere = true,
    };
    using TObject = TCdcStreamInfo;
    using TSteps = TChain<NStep::TPlan<>, NStep::TDone>;

    // The part at the table has marked the stream already.
    static void TargetRule(const TCheckContext& c, const TPath::TChecker& checks) {
        CheckStreamExists(checks);
        if (checks && c.Target->LastTxId != c.Id.GetTxId()) {
            checks
                .NotUnderDeleting()
                .NotUnderOperation();
        }
    }

    static void ParentRule(const TCheckContext& c, const TPath::TChecker& checks) {
        CheckStreamTableExists(checks);
        checks
            .IsUnderOperation()
            .IsUnderTheSameOperation(c.Id.GetTxId());
        if (checks && !c.Parent.IsUnderDeleting()) { // a dropped table takes its streams along
            checks.NotAsyncReplicaTable();
        }
        CheckTablePathName(checks, c.Parent);
    }

    static TChecked<> Check(const TCheckContext&) {
        return TNothing{};
    }

    static void Apply(TApplyContext& c, TNothing&) {
        c.TxState->CdcPathId = c.PathId();
    }
};

// Creates the new stream and stops the old one at the same plan step.
struct TRotateStream {
    static constexpr TPartDesc Desc{
        .Name = "TRotateCdcStream",
        .Type = TTxState::TxRotateCdcStream,
        .Kind = EKind::Create,
        .Target = NKikimrSchemeOp::EPathTypeCdcStream,
        .ParentElsewhere = true,
    };
    using TObject = TCdcStreamInfo;
    using TSteps = TChain<NStep::TPlan<>, NStep::TDone>;
    using EState = TCdcStreamInfo::EState;

    static TString Name(const TTxTransaction& tx) {
        return tx.GetRotateCdcStream().GetNewStream().GetStreamDescription().GetName();
    }

    static TPath OldStream(const TCheckContext& c) {
        return c.Parent.Child(c.Tx.GetRotateCdcStream().GetOldStreamName());
    }

    static TPathId SourcePath(const TCheckContext& c, const TNewStream&) {
        return OldStream(c)->PathId;
    }

    static void ParentRule(const TCheckContext& c, const TPath::TChecker& checks) {
        CheckStreamTable(checks, c.Parent);
    }

    static void TargetRule(const TCheckContext& c, const TPath::TChecker& checks) {
        CheckNewStreamPath(checks, c.Target, !c.Tx.GetFailOnExist(), c.UserToken);
    }

    static TChecked<TNewStream> Check(const TCheckContext& c) {
        const auto old = OldStream(c);
        const auto checks = old.Check();
        CheckStreamExists(checks);
        checks.NotUnderDeleting();
        if (!checks) {
            return TRefusal::From(checks);
        }
        if (const auto state = c.SS.CdcStreams.at(old->PathId)->State; state != EState::ECdcStreamStateReady) {
            return CannotSwitch(state, EState::ECdcStreamStateDisabled);
        }
        return CheckNewStream(c, c.Tx.GetRotateCdcStream().GetNewStream());
    }

    static void NewPath(const TCheckContext&, TNewStream& stream, TNewPath& path) {
        path.UserAttrs = stream.Attrs;
    }

    static void Apply(TApplyContext& c, TNewStream& stream) {
        const auto& old = c.TxState->SourcePathId;
        c.Changes.LockPath(old, NKikimrSchemeOp::EPathStateAlter);
        c.Changes.Edit<TCdcStreamInfo>(old).CreateNextVersion()->State = EState::ECdcStreamStateDisabled;
        c.Changes.Create(c.PathId(), stream.Info);
    }

    static void OnPlan(TStepContext& c) {
        const auto& old = c.TxState.SourcePathId;
        c.Changes.Edit<TCdcStreamInfo>(c.PathId()).FinishAlter();
        c.Changes.Edit<TCdcStreamInfo>(old).FinishAlter();
        c.Changes.Publish(old);
    }
};

// The part at the table: tells the DataShards and raises the version of the table and its indexes.

// All parts of a request that touch the table agree on one version.
ui64 TakeTableVersion(TStepContext& c) {
    auto& table = c.Changes.Edit<TTableInfo>(c.PathId());
    table.InitAlterData(c.Id);
    c.Changes.Rows([id = c.PathId()](TSchemeShard& ss, NIceDb::TNiceDb& db) {
        ss.PersistAddAlterTable(db, id, ss.Tables.at(id)->AlterData);
    });
    return *table.AlterData->CoordinatedSchemaVersion;
}

// Indexes are published before their table.
void ApplyTableVersion(TStepContext& c) {
    const auto id = c.PathId();
    auto& table = c.Changes.Edit<TTableInfo>(id);
    Y_ABORT_UNLESS(table.AlterData && table.AlterData->CoordinatedSchemaVersion);
    const ui64 version = Max(table.AlterVersion, *table.AlterData->CoordinatedSchemaVersion);
    table.AlterVersion = version;
    const bool last = table.ReleaseAlterData(c.Id);
    c.Changes.Rows([id, last](TSchemeShard& ss, NIceDb::TNiceDb& db) {
        ss.PersistTableAlterVersion(db, id, ss.Tables.at(id));
        if (last) {
            ss.PersistClearAlterTableFull(db, id);
        }
    });

    const auto parent = c.Target.Parent();
    if (parent->IsTableIndex()) {
        c.Changes.RaiseIndexVersion(parent->PathId, version);
        c.Changes.ChildrenChanged(parent->PathId);
        c.Changes.Publish(id);
        c.Changes.ChildrenChanged(parent->ParentPathId);
        return;
    }
    for (const auto& [_, childId] : c.Target->GetChildren()) {
        const auto child = c.SS.PathsById.at(childId);
        if (child->IsTableIndex() && !child->Dropped() && c.Changes.RaiseIndexVersion(childId, version)) {
            c.Changes.Publish(childId);
        }
    }
    c.Changes.Publish(id);
}

// The only stream that this request creates or alters at the table.
TPathId FindStream(const TStepContext& c) {
    for (const auto& [_, childId] : c.Target->GetChildren()) {
        const auto child = c.SS.PathsById.at(childId);
        if (child->IsCdcStream() && !child->Dropped() && child->LastTxId == c.Id.GetTxId()) {
            return childId;
        }
    }
    Y_ABORT_S("No stream of operation " << c.Id);
}

template <class TSnapshot>
void FillSnapshot(const TStepContext& c, TSnapshot& snapshot) {
    const auto txId = c.SS.GetSingleTableSnapshot(c.PathId());
    snapshot.SetStep(ui64(c.SS.SnapshotsStepIds.at(txId)));
    snapshot.SetTxId(ui64(txId));
}

void DescribeNewVersion(const TStepContext& c, const TPathId& stream, NKikimrSchemeOp::TCdcStreamDescription& desc) {
    c.SS.DescribeCdcStream(stream, c.SS.PathsById.at(stream)->Name, c.SS.CdcStreams.at(stream)->AlterData, desc);
}

template <class TNotice, class TLast = NStep::TDone>
using TAtTableSteps = TChain<
    NStep::TProposeToDataShards<TNotice>,
    NStep::TPlan<NStep::EPlan::WithShards>,
    NStep::TWaitShards,
    TLast>;

void BeginAtTable(TApplyContext& c, TTxState::ETxType type, const TPathId& source = InvalidPathId) {
    c.Changes.LockPath(c.PathId(), NKikimrSchemeOp::EPathStateAlter);
    c.CreateTx(type, c.PathId(), source);
    for (const auto& split : c.SS.Tables.at(c.PathId())->GetSplitOpsInFlight()) {
        c.OnComplete.Dependence(split.GetTxId(), c.Id.GetTxId());
    }
}

std::optional<TRefusal> CheckTableLocks(const TCheckContext& c, bool withSnapshot = false) {
    const auto id = c.Target->PathId;
    if (TString error; !c.SS.CheckLocks(id, c.Tx, error)) {
        return TRefusal{StatusMultipleModifications, error};
    }
    if (withSnapshot && !c.SS.HasTableSnapshot(id)) {
        return TRefusal{StatusPreconditionFailed, TStringBuilder() << "Table has no snapshots: pathId# " << id};
    }
    return std::nullopt;
}

// Another part of this request has created or altered the stream.
std::optional<TRefusal> CheckOwnStream(const TCheckContext& c, const TPath& stream) {
    const auto checks = stream.Check();
    CheckStreamExists(checks);
    checks
        .IsUnderOperation()
        .IsUnderTheSameOperation(c.Id.GetTxId());
    return checks ? std::nullopt : std::make_optional(TRefusal::From(checks));
}

struct TCreateNotice {
    static void Fill(TStepContext& c, NKikimrTxDataShard::TFlatSchemeTransaction& body) {
        auto& notice = *body.MutableCreateCdcStreamNotice();
        NCdcStreamAtTable::FillNotice(c.PathId(), c.Operation, notice);
        notice.SetTableSchemaVersion(TakeTableVersion(c));
    }
};

struct TStartScan {
    static void Run(TStepContext& c) {
        if (!AppData()->DisableCdcAutoSwitchingToReadyStateForTests) {
            c.Operation.OnComplete.Send(c.SS.SelfId(), new TEvPrivate::TEvRunCdcStreamScan(FindStream(c)));
        }
    }
};

constexpr TStringBuf DoneBarrier = "DoneBarrier";

template <bool InitialScan>
struct TCreateStreamAtTable {
    static constexpr TPartDesc Desc{
        .Name = "TNewCdcStreamAtTable",
        .Type = InitialScan ? TTxState::TxCreateCdcStreamAtTableWithInitialScan : TTxState::TxCreateCdcStreamAtTable,
        .Kind = EKind::Own,
    };
    // The scan starts when all other parts are done.
    using TSteps = TAtTableSteps<TCreateNotice,
        std::conditional_t<InitialScan, NStep::TBarrier<TTxState::Done, DoneBarrier, TStartScan>, NStep::TDone>>;

    static void Resolve(TCheckContext& c) {
        c.Target = c.Resolve(c.Tx.GetWorkingDir()).Child(c.Tx.GetCreateCdcStream().GetTableName());
    }

    static TChecked<> Check(const TCheckContext& c) {
        const auto checks = c.Target.Check();
        NCdcStreamAtTable::CheckSrcDirOnPropose(checks, c.Target, InitialScan ? c.Id.GetTxId() : InvalidTxId, GetStreamAccess(c.Tx));
        if (!checks) {
            return TRefusal::From(checks);
        }
        NKikimrScheme::EStatus status;
        if (TString error; !c.SS.CanCreateSingleSnapshot(c.Target->PathId, c.Id.GetTxId(), status, error)) {
            return TRefusal{status, error};
        }
        return TNothing{};
    }

    static void Apply(TApplyContext& c, TNothing&) {
        BeginAtTable(c, Desc.Type);
        if (const auto stream = c.Target.Child(c.Tx.GetCreateCdcStream().GetStreamDescription().GetName()); stream.IsResolved()) {
            c.TxState->CdcPathId = stream->PathId;
        }
        if constexpr (InitialScan) {
            c.Changes.CreateSnapshot(c.PathId(), c.Id.GetTxId());
        }
    }

    static void OnPlan(TStepContext& c) {
        ApplyTableVersion(c);
        if constexpr (InitialScan) {
            c.Changes.SetSnapshotStep(c.Id.GetTxId(), c.Step);
        }
    }
};

template <bool DropSnapshot>
struct TAlterNotice {
    static void Fill(TStepContext& c, NKikimrTxDataShard::TFlatSchemeTransaction& body) {
        auto& notice = *body.MutableAlterCdcStreamNotice();
        c.PathId().ToProto(notice.MutablePathId());
        notice.SetTableSchemaVersion(TakeTableVersion(c));
        DescribeNewVersion(c, FindStream(c), *notice.MutableStreamDescription());
        if constexpr (DropSnapshot) {
            FillSnapshot(c, *notice.MutableDropSnapshot());
        }
    }
};

template <bool DropSnapshot>
struct TAlterStreamAtTable {
    static constexpr TPartDesc Desc{
        .Name = "TAlterCdcStreamAtTable",
        .Type = DropSnapshot ? TTxState::TxAlterCdcStreamAtTableDropSnapshot : TTxState::TxAlterCdcStreamAtTable,
        .Kind = EKind::Own,
    };
    using TSteps = TAtTableSteps<TAlterNotice<DropSnapshot>>;

    static void Resolve(TCheckContext& c) {
        c.Target = c.Resolve(c.Tx.GetWorkingDir()).Child(c.Tx.GetAlterCdcStream().GetTableName(), TPath::TSplitChildTag{});
    }

    static TChecked<TPathId> Check(const TCheckContext& c) {
        const auto checks = c.Target.Check();
        CheckStreamTable(checks, c.Target);
        if (!checks) {
            return TRefusal::From(checks);
        }
        const auto stream = c.Target.Child(c.Tx.GetAlterCdcStream().GetStreamName());
        if (auto refusal = CheckOwnStream(c, stream)) {
            return *refusal;
        }
        if (auto refusal = CheckTableLocks(c, DropSnapshot)) {
            return *refusal;
        }
        return stream->PathId;
    }

    static void Apply(TApplyContext& c, TPathId& stream) {
        BeginAtTable(c, Desc.Type);
        c.TxState->CdcPathId = stream;
    }

    static void OnPlan(TStepContext& c) {
        ApplyTableVersion(c);
        if constexpr (DropSnapshot) {
            c.Changes.RemoveSnapshot(c.PathId(), c.SS.GetSingleTableSnapshot(c.PathId()));
        }
    }
};

template <bool DropSnapshot>
struct TDropNotice {
    static void Fill(TStepContext& c, NKikimrTxDataShard::TFlatSchemeTransaction& body) {
        auto& notice = *body.MutableDropCdcStreamNotice();
        c.PathId().ToProto(notice.MutablePathId());
        notice.SetTableSchemaVersion(TakeTableVersion(c));
        for (const auto& [_, childId] : c.Target->GetChildren()) {
            const auto child = c.SS.PathsById.at(childId);
            if (child->IsCdcStream() && child->PlannedToDrop()) {
                childId.ToProto(notice.AddStreamPathId());
            }
        }
        if constexpr (DropSnapshot) {
            FillSnapshot(c, *notice.MutableDropSnapshot());
        }
    }
};

template <bool DropSnapshot>
struct TDropStreamAtTable {
    static constexpr TPartDesc Desc{
        .Name = "TDropCdcStreamAtTable",
        .Type = DropSnapshot ? TTxState::TxDropCdcStreamAtTableDropSnapshot : TTxState::TxDropCdcStreamAtTable,
        .Kind = EKind::Own,
    };
    using TSteps = TAtTableSteps<TDropNotice<DropSnapshot>>;

    static void Resolve(TCheckContext& c) {
        c.Target = c.Resolve(c.Tx.GetWorkingDir()).Child(c.Tx.GetDropCdcStream().GetTableName());
    }

    static TChecked<TVector<TPathId>> Check(const TCheckContext& c) {
        const auto checks = c.Target.Check();
        CheckStreamTable(checks, c.Target);
        checks.NotUnderOperation();
        if (!checks) {
            return TRefusal::From(checks);
        }
        TVector<TPathId> streams;
        for (const auto& name : c.Tx.GetDropCdcStream().GetStreamName()) {
            const auto stream = c.Target.Child(name);
            const auto checks = stream.Check();
            CheckStreamExists(checks);
            checks
                .NotUnderDeleting()
                .NotUnderOperation();
            if (!checks) {
                return TRefusal::From(checks);
            }
            streams.push_back(stream->PathId);
        }
        if (auto refusal = CheckTableLocks(c, DropSnapshot)) {
            return *refusal;
        }
        return streams;
    }

    static void Apply(TApplyContext& c, TVector<TPathId>& streams) {
        BeginAtTable(c, Desc.Type);
        for (const auto& stream : streams) {
            c.Changes.LockPath(stream, NKikimrSchemeOp::EPathStateDrop);
            c.Changes.Publish(stream);
        }
    }

    static void OnPlan(TStepContext& c) {
        ApplyTableVersion(c);
        if constexpr (DropSnapshot) {
            c.Changes.RemoveSnapshot(c.PathId(), c.SS.GetSingleTableSnapshot(c.PathId()));
        }
    }
};

struct TRotateNotice {
    static void Fill(TStepContext& c, NKikimrTxDataShard::TFlatSchemeTransaction& body) {
        auto& notice = *body.MutableRotateCdcStreamNotice();
        c.PathId().ToProto(notice.MutablePathId());
        notice.SetTableSchemaVersion(TakeTableVersion(c));
        c.TxState.SourcePathId.ToProto(notice.MutableOldStreamPathId());
        DescribeNewVersion(c, c.TxState.CdcPathId, *notice.MutableNewStreamDescription());
    }
};

struct TRotateStreamAtTable {
    static constexpr TPartDesc Desc{
        .Name = "TRotateCdcStreamAtTable",
        .Type = TTxState::TxRotateCdcStreamAtTable,
        .Kind = EKind::Own,
    };
    using TSteps = TAtTableSteps<TRotateNotice>;

    struct TStreams {
        TPathId Old;
        TPathId New;
    };

    static void Resolve(TCheckContext& c) {
        c.Target = c.Resolve(c.Tx.GetWorkingDir()).Child(c.Tx.GetRotateCdcStream().GetTableName(), TPath::TSplitChildTag{});
    }

    static TChecked<TStreams> Check(const TCheckContext& c) {
        const auto& op = c.Tx.GetRotateCdcStream();
        const auto checks = c.Target.Check();
        CheckStreamTable(checks, c.Target);
        if (!checks) {
            return TRefusal::From(checks);
        }
        const auto oldStream = c.Target.Child(op.GetOldStreamName());
        const auto newStream = c.Target.Child(op.GetNewStream().GetStreamDescription().GetName());
        for (const auto& stream : {oldStream, newStream}) {
            if (auto refusal = CheckOwnStream(c, stream)) {
                return *refusal;
            }
        }
        if (auto refusal = CheckTableLocks(c)) {
            return *refusal;
        }
        NKikimrScheme::EStatus status;
        if (TString error; !c.SS.CanCreateSingleSnapshot(c.Target->PathId, c.Id.GetTxId(), status, error)) {
            return TRefusal{status, error};
        }
        return TStreams{oldStream->PathId, newStream->PathId};
    }

    static void Apply(TApplyContext& c, TStreams& streams) {
        BeginAtTable(c, Desc.Type, streams.Old);
        c.TxState->CdcPathId = streams.New;
    }

    static void OnPlan(TStepContext& c) {
        ApplyTableVersion(c);
    }
};

// The stored type tells whether the part has a snapshot, so it is a part of its own.
template <template <bool> class TPart, class TFrom>
ISubOperation::TPtr MakeAtTable(TOperationId id, const TFrom& from, bool withSnapshot) {
    if (withSnapshot) {
        return MakeSubOperation<TDeclared<TPart<true>>>(id, from);
    }
    return MakeSubOperation<TDeclared<TPart<false>>>(id, from);
}

} // namespace

DECL_PART_FACTORY(CreateNewCdcStreamImpl, TCreateStream)
DECL_PART_FACTORY(CreateAlterCdcStreamImpl, TAlterStream)
DECL_PART_FACTORY(CreateDropCdcStreamImpl, TDropStream)
DECL_PART_FACTORY(CreateRotateCdcStreamImpl, TRotateStream)
DECL_PART_FACTORY(CreateRotateCdcStreamAtTable, TRotateStreamAtTable)

ISubOperation::TPtr CreateNewCdcStreamAtTable(TOperationId id, const TTxTransaction& tx, bool initialScan) {
    return MakeAtTable<TCreateStreamAtTable>(id, tx, initialScan);
}

ISubOperation::TPtr CreateNewCdcStreamAtTable(TOperationId id, TTxState::ETxState state, bool initialScan) {
    return MakeAtTable<TCreateStreamAtTable>(id, state, initialScan);
}

ISubOperation::TPtr CreateAlterCdcStreamAtTable(TOperationId id, const TTxTransaction& tx, bool dropSnapshot) {
    return MakeAtTable<TAlterStreamAtTable>(id, tx, dropSnapshot);
}

ISubOperation::TPtr CreateAlterCdcStreamAtTable(TOperationId id, TTxState::ETxState state, bool dropSnapshot) {
    return MakeAtTable<TAlterStreamAtTable>(id, state, dropSnapshot);
}

ISubOperation::TPtr CreateDropCdcStreamAtTable(TOperationId id, const TTxTransaction& tx, bool dropSnapshot) {
    return MakeAtTable<TDropStreamAtTable>(id, tx, dropSnapshot);
}

ISubOperation::TPtr CreateDropCdcStreamAtTable(TOperationId id, TTxState::ETxState state, bool dropSnapshot) {
    return MakeAtTable<TDropStreamAtTable>(id, state, dropSnapshot);
}

} // namespace NKikimr::NSchemeShard
