#include <ydb/core/tx/schemeshard/declarative/declared.h>

#include <ydb/core/tx/sequenceshard/public/events.h>

namespace NKikimr::NSchemeShard {

namespace {

using namespace NDecl;
using TDescription = NKikimrSchemeOp::TSequenceDescription;
namespace NShardEv = NSequenceShard::TEvSequenceShard;
namespace NReply = NKikimrTxSequenceShard;

constexpr TStringBuf CopyTableBarrier = "CopyTableBarrier";
constexpr TStringBuf RenamePathBarrier = "RenamePathBarrier";

// Messages of the sequence shard.

template <class TEvent, class... TArgs>
THolder<TEvent> NewRequest(const TStepContext& c, const TPathId& sequence, const TArgs&... args) {
    auto event = MakeHolder<TEvent>(sequence, args...);
    event->Record.SetTxId(ui64(c.Id.GetTxId()));
    event->Record.SetTxPartId(c.Id.GetSubTxId());
    return event;
}

template <class TEvent, auto... GOOD>
struct TShardReply {
    using TReply = TEvent;

    static TTabletId From(const auto& reply) {
        return TTabletId(reply.Record.GetOrigin());
    }

    static EReply OnReply(TStepContext&, const TShardIdx&, const TReply& reply) {
        using TRecord = std::decay_t<decltype(reply.Record)>;
        const auto status = reply.Record.GetStatus();
        if (((status == GOOD) || ...)) {
            return EReply::Done;
        }
        return status == TRecord::PIPE_OUTDATED ? EReply::Wait : EReply::Stop; // the newer pipe has its own request
    }
};

void FillValues(auto& record, const TDescription& from) {
    if (from.HasMinValue()) {
        record.SetMinValue(from.GetMinValue());
    }
    if (from.HasMaxValue()) {
        record.SetMaxValue(from.GetMaxValue());
    }
    if (from.HasStartValue()) {
        record.SetStartValue(from.GetStartValue());
    }
    if (from.HasCache()) {
        record.SetCache(from.GetCache());
    }
    if (from.HasIncrement()) {
        record.SetIncrement(from.GetIncrement());
    }
    if (from.HasCycle()) {
        record.SetCycle(from.GetCycle());
    }
}

struct TCreateAtShard : TShardReply<NShardEv::TEvCreateSequenceResult,
    NReply::TEvCreateSequenceResult::SUCCESS, NReply::TEvCreateSequenceResult::SEQUENCE_ALREADY_EXISTS>
{
    static THolder<IEventBase> Request(TStepContext& c, const TShardIdx&) {
        auto event = NewRequest<NShardEv::TEvCreateSequence>(c, c.PathId());
        auto& record = event->Record;
        if (c.TxState.SourcePathId) {
            record.SetFrozen(true); // TTakeValues brings the values
            return event;
        }
        const auto& description = c.SS.Sequences.at(c.PathId())->AlterData->Description;
        FillValues(record, description);
        if (description.HasSetVal()) {
            record.MutableSetVal()->SetNextValue(description.GetSetVal().GetNextValue());
            record.MutableSetVal()->SetNextUsed(description.GetSetVal().GetNextUsed());
        }
        return event;
    }
};

struct TUpdateAtShard : TShardReply<NShardEv::TEvUpdateSequenceResult, NReply::TEvUpdateSequenceResult::SUCCESS> {
    static THolder<IEventBase> Request(TStepContext& c, const TShardIdx&) {
        auto event = NewRequest<NShardEv::TEvUpdateSequence>(c, c.PathId());
        const auto& description = c.SS.Sequences.at(c.PathId())->AlterData->Description;
        FillValues(event->Record, description);
        if (description.HasSetVal()) {
            event->Record.SetNextValue(description.GetSetVal().GetNextValue());
            event->Record.SetNextUsed(description.GetSetVal().GetNextUsed());
        }
        return event;
    }
};

struct TDropAtShard : TShardReply<NShardEv::TEvDropSequenceResult,
    NReply::TEvDropSequenceResult::SUCCESS, NReply::TEvDropSequenceResult::SEQUENCE_NOT_FOUND>
{
    static THolder<IEventBase> Request(TStepContext& c, const TShardIdx&) {
        return NewRequest<NShardEv::TEvDropSequence>(c, c.PathId());
    }
};

struct TDropSourceAtShard : TDropAtShard {
    static THolder<IEventBase> Request(TStepContext& c, const TShardIdx&) {
        return NewRequest<NShardEv::TEvDropSequence>(c, c.TxState.SourcePathId);
    }

    static void After(TStepContext& c) {
        c.Changes.Remove<TSequenceInfo>(c.TxState.SourcePathId);
    }
};

// The new sequence goes on from the position of its source.
struct TTakeValues : TShardReply<NShardEv::TEvRestoreSequenceResult,
    NReply::TEvRestoreSequenceResult::SUCCESS, NReply::TEvRestoreSequenceResult::SEQUENCE_ALREADY_ACTIVE>
{
    using TFirstReply = NShardEv::TEvGetSequenceResult;

    static THolder<IEventBase> Request(TStepContext& c, const TShardIdx&) {
        return NewRequest<NShardEv::TEvGetSequence>(c, c.TxState.SourcePathId);
    }

    static THolder<IEventBase> Next(TStepContext& c, const TShardIdx&, const TFirstReply& reply) {
        const auto& values = reply.Record;
        if (values.GetStatus() != NReply::TEvGetSequenceResult::SUCCESS) {
            return nullptr;
        }
        auto& description = c.Changes.Edit<TSequenceInfo>(c.PathId()).Description;
        description.SetMinValue(values.GetMinValue());
        description.SetMaxValue(values.GetMaxValue());
        description.SetStartValue(values.GetStartValue());
        description.SetCache(values.GetCache());
        description.SetIncrement(values.GetIncrement());
        description.SetCycle(values.GetCycle());
        description.MutableSetVal()->SetNextValue(values.GetNextValue());
        description.MutableSetVal()->SetNextUsed(values.GetNextUsed());
        return NewRequest<NShardEv::TEvRestoreSequence>(c, c.PathId(), values);
    }
};

// Rules for paths.

// A sequence lives in a directory, in a table or in a table of an index.
void CheckHome(const TCheckContext& c, const TPath& home, const TPath::TChecker& checks) {
    if (home.Parent()->IsTableIndex()) {
        checks
            .IsInsideTableIndexPath()
            .IsUnderTheSameOperation(c.Id.GetTxId());
    } else if (home->IsTable()) {
        checks.IsCommonSensePath();
        if (home.IsUnderOperation()) {
            checks.IsUnderTheSameOperation(c.Id.GetTxId());
        }
    } else {
        checks
            .IsCommonSensePath()
            .IsLikeDirectory();
    }
}

void CheckAlive(const TPath::TChecker& checks) {
    checks
        .NotEmpty()
        .NotUnderDomainUpgrade()
        .IsAtLocalSchemeShard()
        .IsResolved()
        .NotDeleted()
        .NotUnderDeleting();
}

// The common rule, but a sequence of a table may be deeper than the limit.
void CheckNewSequence(const TCheckContext& c, const TPath::TChecker& checks) {
    checks.IsAtLocalSchemeShard();
    if (c.Target.IsResolved()) {
        checks
            .NotUnderDeleting()
            .FailOnExist(NKikimrSchemeOp::EPathTypeSequence, !c.Tx.GetFailOnExist());
    } else {
        checks
            .NotEmpty()
            .NotResolved();
    }
    if (!checks) {
        return;
    }
    checks.IsValidLeafName(c.UserToken);
    if (!c.Parent->IsTable()) {
        checks.DepthLimit();
    }
    checks
        .PathsLimit()
        .DirChildrenLimit()
        .IsValidACL(c.Tx.GetModifyACL().GetDiffACL());
}

std::optional<TRefusal> NotInIndex() {
    return TRefusal{NKikimrScheme::StatusNameConflict, "sequences are not allowed in indexes"};
}

bool IsIndexTable(const TPath& path) {
    return path.IsResolved() && path.Parent()->IsTableIndex();
}

// Values.

TRefusal BadValue(const TString& reason) {
    return {NKikimrScheme::StatusInvalidParameter, reason};
}

std::optional<std::pair<i64, i64>> TypeRange(const TDescription& sequence, TString& error) {
    return ValidateSequenceType(sequence.GetName(), sequence.GetDataType(), *AppData()->TypeRegistry,
        AppData()->FeatureFlags.GetEnableTablePgTypes(), error);
}

TChecked<TDescription> WithDefaults(TDescription result) {
    if (!result.HasDataType()) {
        result.SetDataType(NScheme::TypeName(NScheme::NTypeIds::Int64));
    }
    TString error;
    const auto range = TypeRange(result, error);
    if (!range) {
        return BadValue(error);
    }
    if (!result.GetIncrement()) {
        result.SetIncrement(1);
    }
    const bool up = result.GetIncrement() > 0;
    if (!result.HasMinValue()) {
        result.SetMinValue(up ? 1 : range->first);
    }
    if (!result.HasMaxValue()) {
        result.SetMaxValue(up ? range->second : -1);
    }
    if (!result.HasStartValue()) {
        result.SetStartValue(up ? result.GetMinValue() : result.GetMaxValue());
    }
    if (!result.HasCache()) {
        result.SetCache(1);
    }
    result.SetCycle(result.GetCycle());
    return result;
}

TChecked<TDescription> WithChanges(TDescription result, const TDescription& alter) {
    if (alter.HasDataType()) {
        result.SetDataType(alter.GetDataType());
    }
    TString error;
    const auto range = TypeRange(result, error);
    if (!range) {
        return BadValue(error);
    }
    if (alter.HasIncrement() && !alter.GetIncrement()) {
        return BadValue("INCREMENT must not be zero");
    }
    FillValues(result, alter);

    const i64 min = result.GetMinValue();
    const i64 max = result.GetMaxValue();
    const i64 start = result.GetStartValue();
    if (max > range->second) {
        return BadValue(TStringBuilder() << "MAXVALUE (" << max << ") is out of range for sequence data type " << result.GetDataType());
    }
    if (min < range->first) {
        return BadValue(TStringBuilder() << "MINVALUE (" << min << ") is out of range for sequence data type " << result.GetDataType());
    }
    if (min >= max) {
        return BadValue(TStringBuilder() << "MINVALUE (" << min << ") must be less than MAXVALUE (" << max << ")");
    }
    if (start > max) {
        return BadValue(TStringBuilder() << "START value (" << start << ") cannot be greater than MAXVALUE (" << max << ")");
    }
    if (start < min) {
        return BadValue(TStringBuilder() << "START value (" << start << ") cannot be less than MINVALUE (" << min << ")");
    }

    if (alter.GetRestart()) {
        const i64 next = alter.HasSetVal() ? alter.GetSetVal().GetNextValue() : start;
        if (next > max) {
            return BadValue(TStringBuilder() << "RESTART value (" << next << ") cannot be greater than MAXVALUE (" << max << ")");
        }
        if (next < min) {
            return BadValue(TStringBuilder() << "RESTART value (" << next << ") cannot be less than MINVALUE (" << min << ")");
        }
        result.MutableSetVal()->SetNextValue(next);
        result.MutableSetVal()->SetNextUsed(next == (result.GetIncrement() > 0 ? max : min));
    }
    return result;
}

// Changes.

TShardIdx ShardOf(const TSequenceInfo& sequence) {
    return FromProto(*sequence.Sharding.GetSequenceShards().rbegin());
}

// The tablet serves all sequences of the database. An operation that still creates it goes first.
void UseSequenceShard(TApplyContext& c, TSequenceInfo& sequence, const TShardIdx& shard) {
    sequence.Sharding.ClearSequenceShards();
    auto& stored = *sequence.Sharding.AddSequenceShards();
    stored.SetOwnerId(shard.GetOwnerId());
    stored.SetLocalId(ui64(shard.GetLocalId()));

    if (!FindIfPtr(c.TxState->Shards, [&](const auto& used) { return used.Idx == shard; })) {
        c.Changes.UseSharedShard(*c.TxState, shard, TTxState::ConfigureParts);
        c.OnComplete.Dependence(c.SS.ShardInfos.at(shard).CurrentTxId, c.Id.GetTxId());
    }
}

// Version zero is stored until the plan step.
void CreateSequence(TApplyContext& c, const TDescription& description, ui64 version, const TShardIdx& shard) {
    TSequenceInfo::TPtr sequence = new TSequenceInfo(0);
    sequence->AlterData = new TSequenceInfo(version);
    sequence->AlterData->Description = description;
    UseSequenceShard(c, *sequence->AlterData, shard);
    c.Changes.Create(c.PathId(), sequence);
}

void ApplyAlter(TStepContext& c) {
    c.Changes.Replace(c.PathId(), c.SS.Sequences.at(c.PathId())->AlterData);
}

struct TNewSequence {
    TDescription Description;
    std::optional<TShardIdx> Shard;
    TChannelsBindings Channels; // for a new shard
};

struct TCreateSequence {
    static constexpr TPartDesc Desc{
        .Name = "TCreateSequence",
        .Type = TTxState::TxCreateSequence,
        .Kind = EKind::Create,
        .Target = NKikimrSchemeOp::EPathTypeSequence,
    };
    using TObject = TSequenceInfo;
    using TSteps = TChain<
        NStep::TCreateShards,
        NStep::TAsk<TTxState::ConfigureParts, TCreateAtShard>,
        NStep::TPlan<>,
        NStep::TDone>;

    static TString Name(const TTxTransaction& tx) {
        return tx.GetSequence().GetName();
    }

    static std::optional<TRefusal> CheckRequest(const TCheckContext& c) {
        const auto name = Name(c.Tx);
        const bool known = name == NTableIndex::NKMeans::IdColumnSequence || name == NTableIndex::NFulltext::GenSequence;
        return IsIndexTable(c.Parent) && !known ? NotInIndex() : std::nullopt;
    }

    static void ParentRule(const TCheckContext& c, const TPath::TChecker& checks) {
        CheckAlive(checks);
        checks.FailOnRestrictedCreateInTempZone(c.Tx.GetAllowCreateInTempDir());
        if (!checks) {
            return;
        }
        if (IsIndexTable(c.Parent)) {
            checks.IsUnderCreating();
        } else if (c.Parent->IsTable()) {
            checks.NotBackupTable();
        } else if (c.Tx.GetAllowAccessToPrivatePaths()) {
            return;
        }
        CheckHome(c, c.Parent, checks);
    }

    static constexpr auto TargetRule = CheckNewSequence;

    static void CheckTarget(const TCheckContext& c, const TPath::TChecker& checks) {
        checks.ShardsLimit(c.Parent.DomainInfo()->GetSequenceShards().empty() ? 1 : 0);
    }

    static TChecked<TNewSequence> Check(const TCheckContext& c) {
        if (TString error; !TSequenceInfo::ValidateCreate(c.Tx.GetSequence(), error)) {
            return TRefusal{NKikimrScheme::StatusSchemeError, error};
        }
        auto description = WithDefaults(c.Tx.GetSequence());
        if (const auto* refusal = std::get_if<TRefusal>(&description)) {
            return *refusal;
        }

        TNewSequence result{.Description = std::get<TDescription>(description)};
        const auto& shards = c.Parent.DomainInfo()->GetSequenceShards();
        if (!shards.empty()) {
            result.Shard = *shards.begin();
        } else if (!c.SS.ResolveTabletChannels(0, c.Parent.GetPathIdForDomain(), result.Channels)) {
            return BadValue("Unable to construct channel binding for sequence shard with the storage pool");
        }
        return result;
    }

    static void Apply(TApplyContext& c, TNewSequence& data) {
        if (!data.Shard) {
            const auto domainId = c.Parent.GetPathIdForDomain();
            const auto shard = c.Changes.CreateShard(*c.TxState,
                TShardInfo::SequenceShardInfo(c.Id.GetTxId(), domainId).WithBindedChannels(data.Channels));
            c.Changes.EditDomain(domainId,
                [&](TSubDomainInfo& domain) { domain.AddSequenceShard(shard); },
                [shard](TSubDomainInfo& domain) { domain.RemoveSequenceShard(shard); });
            data.Shard = shard;
        }
        CreateSequence(c, data.Description, 1, *data.Shard);
    }

    static constexpr auto OnPlan = ApplyAlter;
};

struct TAlterSequence {
    static constexpr TPartDesc Desc{
        .Name = "TAlterSequence",
        .Type = TTxState::TxAlterSequence,
        .Kind = EKind::Alter,
        .Target = NKikimrSchemeOp::EPathTypeSequence,
    };
    using TObject = TSequenceInfo;
    using TSteps = TChain<
        NStep::TAsk<TTxState::ConfigureParts, TUpdateAtShard>,
        NStep::TPlan<>,
        NStep::TDone>;

    static TString Name(const TTxTransaction& tx) {
        return tx.GetSequence().GetName();
    }

    static std::optional<TRefusal> CheckRequest(const TCheckContext& c) {
        return IsIndexTable(c.Parent) && !c.Tx.GetInternal() ? NotInIndex() : std::nullopt;
    }

    static void ParentRule(const TCheckContext& c, const TPath::TChecker& checks) {
        CheckAlive(checks);
        if (checks) {
            IsIndexTable(c.Parent) ? void(checks.IsInsideTableIndexPath()) : CheckHome(c, c.Parent, checks);
        }
    }

    static void TargetRule(const TCheckContext&, const TPath::TChecker& checks) {
        CheckAlive(checks);
        checks
            .IsSequence()
            .NotUnderOperation();
    }

    static TChecked<TDescription> Check(const TCheckContext& c) {
        return WithChanges(c.SS.Sequences.at(c.Target->PathId)->Description, c.Tx.GetSequence());
    }

    static void Apply(TApplyContext& c, TDescription& description) {
        auto& sequence = c.Changes.Edit<TSequenceInfo>(c.PathId());
        const auto next = sequence.CreateNextVersion();
        next->Description = description;
        UseSequenceShard(c, *next, ShardOf(sequence));
    }

    static void OnPlan(TStepContext& c) {
        ApplyAlter(c);
        c.Changes.ChildrenChanged(c.ParentPathId()); // a table shows its sequences
    }
};

// A part of a table copy.
struct TCopySequence {
    static constexpr TPartDesc Desc{
        .Name = "TCopySequence",
        .Type = TTxState::TxCopySequence,
        .Kind = EKind::Create,
        .Target = NKikimrSchemeOp::EPathTypeSequence,
    };
    using TObject = TSequenceInfo;
    using TSteps = TChain<
        NStep::TCreateShards,
        NStep::TAsk<TTxState::ConfigureParts, TCreateAtShard>,
        NStep::TPlan<>,
        NStep::TBarrier<TTxState::CopyTableBarrier, CopyTableBarrier>,
        NStep::TAskTwice<TTxState::ProposedCopySequence, TTakeValues>,
        NStep::TDone>;

    static TString Name(const TTxTransaction& tx) {
        return tx.GetSequence().GetName();
    }

    static void ParentRule(const TCheckContext& c, const TPath::TChecker& checks) {
        CheckAlive(checks);
        checks.FailOnRestrictedCreateInTempZone(c.Tx.GetAllowCreateInTempDir());
        if (checks) {
            CheckHome(c, c.Parent, checks);
        }
    }

    static constexpr auto TargetRule = CheckNewSequence;

    static TChecked<TPathId> Check(const TCheckContext& c) {
        const auto source = c.Resolve(c.Tx.GetCopySequence().GetCopyFrom());
        {
            const auto checks = source.Check();
            CheckAlive(checks);
            checks
                .IsSequence()
                .NotUnderOperation();
            if (!checks) {
                return TRefusal::From(checks);
            }
        }
        if (const auto checks = c.Parent.Check(); !checks.IsTheSameDomain(source)) {
            return TRefusal::From(checks);
        }
        if (TString error; !TSequenceInfo::ValidateCreate(c.Tx.GetSequence(), error)) {
            return TRefusal{NKikimrScheme::StatusSchemeError, error};
        }
        return source->PathId;
    }

    static TPathId SourcePath(const TCheckContext&, const TPathId& source) {
        return source;
    }

    static void Apply(TApplyContext& c, TPathId& source) {
        c.Changes.LockPath(source, NKikimrSchemeOp::EPathStateCopying);
        CreateSequence(c, c.Tx.GetSequence(), 1, ShardOf(*c.SS.Sequences.at(source)));
    }

    static constexpr auto OnPlan = ApplyAlter;
};

struct TDropMovedSource {
    static void Run(TStepContext& c) {
        c.Changes.DropPath(c.TxState.SourcePathId, c.TxState.PlanStep);
    }
};

struct TMoveSequence {
    static constexpr TPartDesc Desc{
        .Name = "TMoveSequence",
        .Type = TTxState::TxMoveSequence,
        .Kind = EKind::Create,
        .Target = NKikimrSchemeOp::EPathTypeSequence,
    };
    using TObject = TSequenceInfo;
    using TSteps = TChain<
        NStep::TCreateShards,
        NStep::TAsk<TTxState::ConfigureParts, TCreateAtShard>,
        NStep::TPlan<>,
        NStep::TWaitPublication,
        NStep::TBarrier<TTxState::DeletePathBarrier, RenamePathBarrier, TDropMovedSource>,
        NStep::TAskTwice<TTxState::ProposedMoveSequence, TTakeValues>,
        NStep::TAsk<TTxState::DropParts, TDropSourceAtShard>,
        NStep::TDone>;

    // The new table of the sequence can have no name yet: it comes from an earlier part of the request.
    static void Resolve(TCheckContext& c) {
        c.Target = TPath::ResolveWithInactive(c.Id, c.Tx.GetMoveSequence().GetDstPath(), c.Raw());
        c.Parent = c.Target.Parent();
    }

    static void ParentRule(const TCheckContext& c, const TPath::TChecker& checks) {
        CheckAlive(checks);
        if (checks && c.Parent.IsUnderOperation()) {
            checks.IsUnderTheSameOperation(c.Id.GetTxId());
        }
        if (checks) {
            CheckHome(c, c.Parent, checks);
        }
    }

    // A name is also free if this request drops or moves its owner.
    static void TargetRule(const TCheckContext& c, const TPath::TChecker& checks) {
        checks.IsAtLocalSchemeShard();
        if (!c.Target.IsResolved()) {
            checks
                .NotEmpty()
                .NotResolved();
        } else if (c.Target.IsUnderDeleting() || c.Target.IsUnderMoving()) {
            checks.IsUnderTheSameOperation(c.Id.GetTxId());
        } else {
            checks
                .IsDeleted()
                .NotUnderOperation();
        }
        checks
            .DepthLimit()
            .IsValidLeafName(c.UserToken)
            .DirChildrenLimit()
            .IsValidACL(c.Tx.GetModifyACL().GetDiffACL());
    }

    static TChecked<TPathId> Check(const TCheckContext& c) {
        const auto source = c.Resolve(c.Tx.GetMoveSequence().GetSrcPath());
        {
            const auto checks = source.Check();
            CheckAlive(checks);
            checks
                .IsSequence()
                .NotUnderOperation();
            if (!checks) {
                return TRefusal::From(checks);
            }
        }
        const auto home = source.Parent();
        {
            const auto checks = home.Check();
            CheckAlive(checks);
            checks.NotAsyncReplicaTable();
            if (checks) {
                CheckHome(c, home, checks);
            }
            if (!checks) {
                return TRefusal::From(checks);
            }
        }
        if (const auto checks = c.Parent.Check(); !checks.IsTheSameDomain(source)) {
            return TRefusal::From(checks);
        }
        if (TString error; !c.SS.CheckLocks(source->PathId, c.Tx, error)) {
            return TRefusal{NKikimrScheme::StatusMultipleModifications, error};
        }
        return source->PathId;
    }

    static void NewPath(const TCheckContext& c, const TPathId& source, TNewPath& path) {
        path.Owner = c.SS.PathsById.at(source)->Owner;
        path.Shadow = true;
    }

    static TPathId SourcePath(const TCheckContext&, const TPathId& source) {
        return source;
    }

    static void Apply(TApplyContext& c, TPathId& source) {
        c.Changes.LockPath(source, NKikimrSchemeOp::EPathStateMoving);
        c.Changes.ChildrenChanged(c.SS.PathsById.at(source)->ParentPathId);
        c.Changes.Publish(source);

        const auto& old = *c.SS.Sequences.at(source);
        CreateSequence(c, old.Description, old.AlterVersion + 1, ShardOf(old));
    }

    static void OnPlan(TStepContext& c) {
        ApplyAlter(c);
        c.Target.Activate();
        c.TxState.PlanStep = c.Step; // the source is dropped with it
        c.Changes.Rows([id = c.Id, step = c.Step](TSchemeShard& ss, NIceDb::TNiceDb& db) { ss.PersistTxPlanStep(db, id, step); });
    }
};

struct TDropSequence {
    static constexpr TPartDesc Desc{
        .Name = "TDropSequence",
        .Type = TTxState::TxDropSequence,
        .Kind = EKind::Drop,
        .Target = NKikimrSchemeOp::EPathTypeSequence,
    };
    using TObject = TSequenceInfo;
    using TSteps = TChain<
        NStep::TAsk<TTxState::DropParts, TDropAtShard>,
        NStep::TPlan<>,
        NStep::TDone>;

    // The common rule without IsCommonSensePath: a sequence also lives inside a table.
    static void TargetRule(const TCheckContext&, const TPath::TChecker& checks) {
        checks
            .NotEmpty()
            .NotUnderDomainUpgrade()
            .IsAtLocalSchemeShard()
            .IsResolved()
            .NotDeleted()
            .IsSequence()
            .NotUnderDeleting()
            .NotUnderOperation();
    }

    static void ParentRule(const TCheckContext& c, const TPath::TChecker& checks) {
        checks
            .NotEmpty()
            .NotUnderDomainUpgrade()
            .IsAtLocalSchemeShard()
            .IsResolved()
            .NotDeleted();
        if (!checks) {
            return;
        }
        if (IsIndexTable(c.Parent)) {
            checks.IsUnderDeleting();
        } else if (!c.Parent->IsTable()) {
            checks.NotUnderDeleting();
        }
        CheckHome(c, c.Parent, checks);
    }

    static TChecked<> Check(const TCheckContext& c) {
        if (c.Parent->IsTable() && !c.Parent.IsUnderDeleting()
            && c.SS.Tables.at(c.Parent->PathId)->IsUsingSequence(c.Target->Name))
        {
            return TRefusal{NKikimrScheme::StatusNameConflict, TStringBuilder() << "cannot delete sequence " << c.Target->Name
                << " used by table " << c.Parent.PathString()};
        }
        return TNothing{};
    }

    static void Apply(TApplyContext& c, TNothing&) {
        for (const auto& shard : c.SS.Sequences.at(c.PathId())->Sharding.GetSequenceShards()) {
            c.Changes.UseSharedShard(*c.TxState, FromProto(shard), TTxState::DropParts);
        }
    }
};

} // namespace

DECL_REQUEST_NAME(ESchemeOpCreateSequence, Sequence)
DECL_PART_FACTORY(CreateNewSequence, TCreateSequence)
DECL_PART_FACTORY(CreateAlterSequence, TAlterSequence)
DECL_PART_FACTORY(CreateCopySequence, TCopySequence)
DECL_PART_FACTORY(CreateMoveSequence, TMoveSequence)
DECL_PART_FACTORY(CreateDropSequence, TDropSequence)

} // namespace NKikimr::NSchemeShard
