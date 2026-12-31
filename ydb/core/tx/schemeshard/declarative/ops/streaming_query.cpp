#include <ydb/core/tx/schemeshard/declarative/declared.h>
#include <ydb/core/tx/schemeshard/declarative/rules.h>

#include <ydb/library/actors/core/event_pb.h>

namespace NKikimr::NSchemeShard {

namespace {

using namespace NDecl;
using TProperties = std::decay_t<decltype(*std::declval<TStreamingQueryInfo>().Properties.MutableProperties())>;

constexpr ui64 MaxPropertiesSize = 2_MB;

bool IsRun(const TStreamingQueryInfo& query) {
    const auto& properties = query.Properties.GetProperties();
    const auto it = properties.find("run");
    return it != properties.end() && it->second == "true";
}

// Takes the value of the old version, or no value if it had none.
void Keep(TProperties& properties, const TProperties& old, const char* name) {
    if (const auto it = old.find(name); it != old.end()) {
        properties[name] = it->second;
    } else {
        properties.erase(name);
    }
}

void KeepIfSet(TProperties& properties, const TProperties& old, const char* name) {
    if (old.contains(name)) {
        Keep(properties, old, name);
    }
}

TString UserSID(const TCheckContext& c) {
    return c.UserToken ? c.UserToken->GetUserSID() : TString();
}

TStreamingQueryInfo::TPtr ParseQuery(const TCheckContext& c, ui64 version) {
    const auto& desc = c.Tx.GetCreateStreamingQuery();
    auto query = MakeIntrusive<TStreamingQueryInfo>();
    query->AlterVersion = version;
    query->Properties = desc.GetProperties();
    if (desc.HasOperationOwnerActorId()) {
        query->OperationOwnerActorId = ActorIdFromProto(desc.GetOperationOwnerActorId());
    }
    return query;
}

std::optional<TRefusal> CheckQuery(const TCheckContext& c, const TStreamingQueryInfo& query, TStringBuf when = {}) {
    if (c.Tx.GetCreateStreamingQuery().HasOperationOwnerActorId() && !query.OperationOwnerActorId) {
        return TRefusal{NKikimrScheme::StatusInvalidParameter, "Operation owner actor id must not be empty"};
    }
    if (const ui64 size = query.Properties.ByteSizeLong(); size > MaxPropertiesSize) {
        return TRefusal{NKikimrScheme::StatusSchemeError, TStringBuilder()
            << "Maximum size of properties must be less or equal equal to " << MaxPropertiesSize << " but got " << size << when};
    }
    return std::nullopt;
}

struct TCreateStreamingQuery {
    static constexpr TPartDesc Desc{
        .Name = "TCreateStreamingQuery",
        .Type = TTxState::TxCreateStreamingQuery,
        .Kind = EKind::Create,
        .Target = NKikimrSchemeOp::EPathTypeStreamingQuery,
        .Quiet = true,
    };
    using TObject = TStreamingQueryInfo;
    using TSteps = TChain<NStep::TPlan<>, NStep::TDone>;

    static TString Name(const TTxTransaction& tx) {
        return tx.GetCreateStreamingQuery().GetName();
    }

    static TChecked<TStreamingQueryInfo::TPtr> Check(const TCheckContext& c) {
        auto query = ParseQuery(c, 1);
        auto& properties = *query->Properties.MutableProperties();
        properties["__created_by"] = properties["__modified_by"] = UserSID(c);
        properties["__created_at"] = properties["__modified_at"] = ToString(c.Ctx.Now().MicroSeconds());
        if (IsRun(*query)) {
            properties["__started_by"] = UserSID(c);
        }
        if (auto refusal = CheckQuery(c, *query)) {
            return *refusal;
        }
        return query;
    }

    static void Apply(TApplyContext& c, TStreamingQueryInfo::TPtr& query) {
        c.TxState->MinStep = TStepId(1);
        c.Changes.AddGauge(COUNTER_RUNNING_STREAMING_QUERY_COUNT, IsRun(*query));
        c.Changes.Create(c.PathId(), query);
    }
};

struct TAlterStreamingQuery {
    static constexpr TPartDesc Desc{
        .Name = "TAlterStreamingQuery",
        .Type = TTxState::TxAlterStreamingQuery,
        .Kind = EKind::Alter,
        .Target = NKikimrSchemeOp::EPathTypeStreamingQuery,
    };
    using TObject = TStreamingQueryInfo;
    using TSteps = TChain<NStep::TPlan<>, NStep::TDone>;

    static constexpr auto Name = TCreateStreamingQuery::Name;

    static void ParentRule(const TCheckContext&, const TPath::TChecker& checks) {
        CheckDirectory(checks);
    }

    static void CheckTarget(const TCheckContext& c, const TPath::TChecker& checks) {
        checks.IsValidACL(c.Tx.GetModifyACL().GetDiffACL());
    }

    static TChecked<TStreamingQueryInfo::TPtr> Check(const TCheckContext& c) {
        const auto& old = *c.SS.StreamingQueries.at(c.Target->PathId);
        const auto& oldProperties = old.Properties.GetProperties();
        auto query = ParseQuery(c, old.AlterVersion + 1);
        auto& properties = *query->Properties.MutableProperties();

        if (!c.Tx.GetReplaceIfExists()) {
            for (const auto& [name, value] : oldProperties) {
                properties.insert({name, value}); // keeps the new value
            }
        }
        for (const char* name : {"__created_by", "__created_at", "__started_by", "__stopped_by"}) {
            KeepIfSet(properties, oldProperties, name);
        }
        // The end of a long operation comes from the service, not from the user.
        if (old.OperationOwnerActorId && !c.Tx.GetCreateStreamingQuery().HasOperationOwnerActorId()) {
            Keep(properties, oldProperties, "__modified_by");
            Keep(properties, oldProperties, "__modified_at");
        } else {
            properties["__modified_by"] = UserSID(c);
            properties["__modified_at"] = ToString(c.Ctx.Now().MicroSeconds());
        }
        if (IsRun(*query) != IsRun(old)) {
            properties[IsRun(*query) ? "__started_by" : "__stopped_by"] = UserSID(c);
        }

        if (auto refusal = CheckQuery(c, *query, " after alter")) {
            return *refusal;
        }
        if (old.OperationOwnerActorId && query->OperationOwnerActorId) {
            return TRefusal{NKikimrScheme::StatusPreconditionFailed, "Streaming query already under operation"};
        }
        return query;
    }

    static void Apply(TApplyContext& c, TStreamingQueryInfo::TPtr& query) {
        c.TxState->MinStep = TStepId(1);
        if (const auto& acl = c.Tx.GetModifyACL().GetDiffACL()) {
            c.Changes.EditPath(c.PathId()).ApplyACL(acl);
        }
        c.Changes.AddGauge(COUNTER_RUNNING_STREAMING_QUERY_COUNT, i64(IsRun(*query)) - i64(IsRun(*c.SS.StreamingQueries.at(c.PathId()))));
        c.Changes.Replace(c.PathId(), query);
    }

    static void OnPlan(TStepContext& c) {
        c.Changes.ChildrenChanged(c.ParentPathId());
    }
};

struct TDropStreamingQuery {
    static constexpr TPartDesc Desc{
        .Name = "TDropStreamingQuery",
        .Type = TTxState::TxDropStreamingQuery,
        .Kind = EKind::Drop,
        .Target = NKikimrSchemeOp::EPathTypeStreamingQuery,
    };
    using TObject = TStreamingQueryInfo;
    using TSteps = TChain<NStep::TPlan<>, NStep::TDone>;

    static TChecked<> Check(const TCheckContext&) {
        return TNothing{};
    }

    static void Apply(TApplyContext&, TNothing&) {
    }

    static void OnPlan(TStepContext& c) {
        c.Changes.AddGauge(COUNTER_RUNNING_STREAMING_QUERY_COUNT, -i64(IsRun(*c.SS.StreamingQueries.at(c.PathId()))));
    }
};

} // namespace

DECL_REQUEST_NAME(ESchemeOpCreateStreamingQuery, CreateStreamingQuery)
DECL_PART_FACTORY(CreateNewStreamingQuery, TCreateStreamingQuery)
DECL_PART_FACTORY(CreateAlterStreamingQuery, TAlterStreamingQuery)
DECL_PART_FACTORY(CreateDropStreamingQuery, TDropStreamingQuery)

ISubOperation::TPtr CreateNewStreamingQuery(TOperationId id, const TTxTransaction& tx, TOperationContext& context) {
    return BuildParts(PlanCreateOrReplace({*context.SS, id, tx, context.Ctx, context}, tx.GetCreateStreamingQuery().GetName(), {
        .Request = "CreateStreamingQuery",
        .Create = CreateNewStreamingQuery,
        .Alter = CreateAlterStreamingQuery,
    }), id).front();
}

} // namespace NKikimr::NSchemeShard
