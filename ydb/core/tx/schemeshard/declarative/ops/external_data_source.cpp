#include <ydb/core/tx/schemeshard/declarative/declared.h>
#include <ydb/core/tx/schemeshard/declarative/ops/external.h>

#include <ydb/core/tx/tiering/tier/object.h>

namespace NKikimr::NSchemeShard {

namespace {

using namespace NDecl;
using TDescription = NKikimrSchemeOp::TExternalDataSourceDescription;

TString AuthMethod(const NKikimrSchemeOp::TAuth& auth) {
    switch (auth.identity_case()) {
    case NKikimrSchemeOp::TAuth::IDENTITY_NOT_SET: return {};
    case NKikimrSchemeOp::TAuth::kServiceAccount: return "SERVICE_ACCOUNT";
    case NKikimrSchemeOp::TAuth::kMdbBasic: return "MDB_BASIC";
    case NKikimrSchemeOp::TAuth::kBasic: return "BASIC";
    case NKikimrSchemeOp::TAuth::kAws: return "AWS";
    case NKikimrSchemeOp::TAuth::kToken: return "TOKEN";
    case NKikimrSchemeOp::TAuth::kIam: return "IAM";
    case NKikimrSchemeOp::TAuth::kNone: return "NONE";
    }
    return {};
}

// Returns the text of the first error.
TString FindError(const TDescription& desc, const NExternalSource::IExternalSourceFactory::TPtr& factory) {
    if (!factory) {
        return "Internal error. External source factory is not set, please contact internal support";
    }
    const auto type = NYql::DatabaseTypeFromString(desc.GetSourceType());
    if (!type) {
        return TStringBuilder() << "Unknown source type: " << desc.GetSourceType();
    }
    try {
        const auto source = factory->GetOrCreate(*type);
        source->ValidateExternalDataSource(desc.SerializeAsString());

        if (auto error = TooLong("length of location", desc.GetLocation().size(), MaxExternalFieldSize)) {
            return error;
        }
        if (auto error = TooLong("length of installation", desc.GetInstallation().size(), MaxExternalFieldSize)) {
            return error;
        }
        if (auto error = TooLong("size of authorization information", desc.GetAuth().ByteSizeLong(), MaxExternalContentSize)) {
            return error;
        }
        const auto method = AuthMethod(desc.GetAuth());
        if (!method) {
            return "Authorization method isn't specified";
        }
        if (!IsIn(source->GetAuthMethods(), method)) {
            return TStringBuilder() << method << " isn't supported for this source type";
        }
        return TooLong("size of properties", desc.GetProperties().ByteSizeLong(), MaxExternalContentSize);
    } catch (...) {
        return CurrentExceptionMessage();
    }
}

TChecked<TExternalDataSourceInfo::TPtr> ParseDataSource(const TCheckContext& c, ui64 version) {
    const auto& desc = c.Tx.GetCreateExternalDataSource();
    if (const auto error = FindError(desc, c.SS.ExternalSourceFactory)) {
        return TRefusal{NKikimrScheme::StatusSchemeError, error};
    }
    auto source = MakeIntrusive<TExternalDataSourceInfo>();
    source->AlterVersion = version;
    source->SourceType = desc.GetSourceType();
    source->Location = desc.GetLocation();
    source->Installation = desc.GetInstallation();
    source->Auth = desc.GetAuth();
    source->Properties = desc.GetProperties();
    return source;
}

struct TCreateExternalDataSource {
    static constexpr TPartDesc Desc{
        .Name = "TCreateExternalDataSource",
        .Type = TTxState::TxCreateExternalDataSource,
        .Kind = EKind::Create,
        .Target = NKikimrSchemeOp::EPathTypeExternalDataSource,
    };
    using TObject = TExternalDataSourceInfo;
    using TSteps = TChain<NStep::TPlan<>, NStep::TDone>;

    static TString Name(const TTxTransaction& tx) {
        return tx.GetCreateExternalDataSource().GetName();
    }

    static constexpr auto CheckRequest = CheckExternalAllowed;

    static TChecked<TExternalDataSourceInfo::TPtr> Check(const TCheckContext& c) {
        return ParseDataSource(c, 1);
    }

    static void Apply(TApplyContext& c, TExternalDataSourceInfo::TPtr& source) {
        c.Changes.Create(c.PathId(), source);
    }
};

struct TAlterExternalDataSource {
    static constexpr TPartDesc Desc{
        .Name = "TAlterExternalDataSource",
        .Type = TTxState::TxAlterExternalDataSource,
        .Kind = EKind::Alter,
        .Target = NKikimrSchemeOp::EPathTypeExternalDataSource,
    };
    using TObject = TExternalDataSourceInfo;
    using TSteps = TChain<NStep::TPlan<>, NStep::TDone>;

    static constexpr auto Name = TCreateExternalDataSource::Name;
    static constexpr auto CheckRequest = CheckExternalAllowed;

    static void ParentRule(const TCheckContext&, const TPath::TChecker& checks) {
        CheckDirectory(checks);
    }

    static bool IsTier(const TCheckContext& c, const TExternalDataSourceInfo& source) {
        return AnyOf(source.ExternalTableReferences.GetReferences(), [&](const auto& reference) {
            return c.Resolve(TPathId::FromProto(reference.GetPathId()))->IsColumnTable();
        });
    }

    static TChecked<TExternalDataSourceInfo::TPtr> Check(const TCheckContext& c) {
        const auto& old = *c.SS.ExternalDataSources.at(c.Target->PathId);
        auto parsed = ParseDataSource(c, old.AlterVersion + 1);
        if (std::holds_alternative<TRefusal>(parsed)) {
            return parsed;
        }
        const auto& source = std::get<TExternalDataSourceInfo::TPtr>(parsed);
        source->ExternalTableReferences = old.ExternalTableReferences;

        if (IsTier(c, *source)) {
            const auto status = NColumnShard::NTiers::TTierConfig().DeserializeFromProto(c.Tx.GetCreateExternalDataSource());
            if (status.IsFail()) {
                return TRefusal{NKikimrScheme::StatusInvalidParameter,
                    "Cannot make this change while the external data source is used as a tiered storage: " + status.GetErrorMessage()};
            }
        }
        if (source->SourceType != old.SourceType) {
            return TRefusal{NKikimrScheme::StatusSchemeError, "Changing external data source type is not allowed"};
        }
        return parsed;
    }

    static void Apply(TApplyContext& c, TExternalDataSourceInfo::TPtr& source) {
        c.Changes.Replace(c.PathId(), source);
        PublishReplaced(c);
    }

    static void OnPlan(TStepContext& c) {
        c.Changes.ChildrenChanged(c.ParentPathId());
    }
};

struct TDropExternalDataSource {
    static constexpr TPartDesc Desc{
        .Name = "TDropExternalDataSource",
        .Type = TTxState::TxDropExternalDataSource,
        .Kind = EKind::Drop,
        .Target = NKikimrSchemeOp::EPathTypeExternalDataSource,
    };
    using TObject = TExternalDataSourceInfo;
    using TSteps = TChain<NStep::TPlan<>, NStep::TDone>;

    static TChecked<> Check(const TCheckContext& c) {
        const auto& users = c.SS.ExternalDataSources.at(c.Target->PathId)->ExternalTableReferences;
        if (users.ReferencesSize()) {
            return TRefusal{NKikimrScheme::StatusSchemeError,
                "Other entities depend on this data source, please remove them at the beginning: " + users.GetReferences(0).GetPath()};
        }
        return TNothing{};
    }

    static void Apply(TApplyContext&, TNothing&) {
    }
};

} // namespace

DECL_REQUEST_NAME(ESchemeOpCreateExternalDataSource, CreateExternalDataSource)
DECL_PART_FACTORY(CreateNewExternalDataSource, TCreateExternalDataSource)
DECL_PART_FACTORY(CreateAlterExternalDataSource, TAlterExternalDataSource)
DECL_PART_FACTORY(CreateDropExternalDataSource, TDropExternalDataSource)

namespace {

TPlanned PlanCreateExternalDataSource(const TPlanContext& c) {
    return PlanExternal(c, c.Tx.GetCreateExternalDataSource().GetName(), {
        .Request = "TCreateExternalDataSource",
        .Create = CreateNewExternalDataSource,
        .Alter = CreateAlterExternalDataSource,
    });
}

} // namespace

DECL_PLANNER(CreateNewExternalDataSource, PlanCreateExternalDataSource)

} // namespace NKikimr::NSchemeShard
