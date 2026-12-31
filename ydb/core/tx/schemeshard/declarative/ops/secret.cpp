#include <ydb/core/tx/schemeshard/declarative/declared.h>
#include <ydb/core/tx/schemeshard/declarative/plan.h>

#include <ydb/core/base/appdata.h>

namespace NKikimr::NSchemeShard {

// A secret does not inherit rights by default, only the right to describe it.
TString InterruptInheritanceExceptDescribe(const TString& initialAcl) {
    NACLib::TACL inherited(initialAcl);
    NACLib::TACL own;
    own.SetInterruptInheritance(true);
    for (const auto& ace : inherited.GetACE()) {
        if (ace.GetAccessRight() & NACLib::EAccessRights::DescribeSchema) {
            own.AddAccess(static_cast<NACLib::EAccessType>(ace.GetAccessType()), NACLib::EAccessRights::DescribeSchema,
                ace.GetSID(), ace.GetInheritanceType());
        }
    }
    return own.SerializeAsString();
}

bool IsValidSecretMode(const NKikimrSchemeOp::TSecretSchemaOp& secret) {
    const auto& unknown = secret.unknown_fields();
    for (int i = 0; i < unknown.field_count(); ++i) {
        if (unknown.field(i).number() == NKikimrSchemeOp::TSecretSchemaOp::kModeFieldNumber) {
            return false;
        }
    }
    return !secret.HasMode() || NKikimrSchemeOp::TSecretDescription::EMode_IsValid(secret.GetMode());
}

namespace {

using namespace NDecl;

using TSecretSteps = TChain<NStep::TPlan<>, NStep::TDone>;

std::optional<TRefusal> CheckSecret(const NKikimrSchemeOp::TSecretSchemaOp& secret) {
    if (secret.HasValueParamName()) {
        return TRefusal{NKikimrScheme::StatusInvalidParameter, "Secret value must be set via Value, however ValueParamName was passed"};
    }
    if (!IsValidSecretMode(secret)) {
        return TRefusal{NKikimrScheme::StatusInvalidParameter, "Invalid secret mode"};
    }
    return std::nullopt;
}

void SetOwnACL(TPathElement& path, const TString& acl) {
    path.ACL = acl;
    ++path.ACLVersion;
}

// The new version waits in AlterData until the plan step.
void FinishAlter(TStepContext& c) {
    c.Changes.Replace(c.PathId(), c.SS.Secrets.at(c.PathId())->AlterData);
}

struct TCreateSecret {
    static constexpr TPartDesc Desc{
        .Name = "TCreateSecret",
        .Type = TTxState::TxCreateSecret,
        .Kind = EKind::Create,
        .Target = NKikimrSchemeOp::EPathTypeSecret,
        .Quiet = true,
    };
    using TObject = TSecretInfo;
    using TSteps = TSecretSteps;

    static TString Name(const TTxTransaction& tx) {
        return tx.GetCreateSecret().GetName();
    }

    static TChecked<> Check(const TCheckContext& c) {
        if (auto refusal = CheckSecret(c.Tx.GetCreateSecret())) {
            return *refusal;
        }
        return TNothing{};
    }

    static void Apply(TApplyContext& c, TNothing&) {
        const auto& create = c.Tx.GetCreateSecret();
        if (c.Tx.GetModifyACL().GetDiffACL().empty()) {
            const bool inherit = create.HasInheritPermissions()
                ? create.GetInheritPermissions()
                : AppData()->AlwaysSetSystemOwner || AppData()->FeatureFlags.GetEnableIdmPermissionsManagement();
            if (!inherit) {
                SetOwnACL(c.Changes.EditPath(c.PathId()), InterruptInheritanceExceptDescribe(c.Target.GetEffectiveACL()));
            }
        }

        NKikimrSchemeOp::TSecretDescription secret;
        secret.SetName(create.GetName());
        secret.SetValue(create.GetValue());
        secret.SetMode(create.HasMode() ? create.GetMode() : NKikimrSchemeOp::TSecretDescription::NONE);
        c.Changes.Create(c.PathId(), TSecretInfo::Create(std::move(secret)));
    }

    static constexpr auto OnPlan = FinishAlter;
};

struct TAlterSecret {
    static constexpr TPartDesc Desc{
        .Name = "TAlterSecret",
        .Type = TTxState::TxAlterSecret,
        .Kind = EKind::Alter,
        .Target = NKikimrSchemeOp::EPathTypeSecret,
    };
    using TObject = TSecretInfo;
    using TSteps = TSecretSteps;

    static TString Name(const TTxTransaction& tx) {
        return tx.GetAlterSecret().GetName();
    }

    static std::optional<TRefusal> CheckRequest(const TCheckContext& c) {
        if (!c.Tx.HasAlterSecret()) {
            return TRefusal{NKikimrScheme::StatusInvalidParameter, "AlterSecret is not present"};
        }
        return std::nullopt;
    }

    static void CheckTarget(const TCheckContext& c, const TPath::TChecker& checks) {
        checks.IsValidACL(c.Tx.GetModifyACL().GetDiffACL());
    }

    static TChecked<> Check(const TCheckContext& c) {
        const auto& alter = c.Tx.GetAlterSecret();
        const auto& secret = *c.SS.Secrets.at(c.Target->PathId);

        if (TString error; !c.SS.CheckLocks(c.Parent->PathId, c.Tx, error)) {
            return TRefusal{NKikimrScheme::StatusMultipleModifications, error};
        }
        if (auto refusal = CheckSecret(alter)) {
            return *refusal;
        }
        // A replace keeps the payload of the create. It never changes a read-only secret.
        const bool replace = c.Tx.GetReplaceIfExists() && c.Tx.HasCreateSecret();
        const bool changesMode = !replace && alter.HasMode() && alter.GetMode() != secret.GetMode();
        if (secret.GetMode() == NKikimrSchemeOp::TSecretDescription::READ_ONLY && !changesMode) {
            return TRefusal{NKikimrScheme::StatusPreconditionFailed, "Cannot modify a read-only secret"};
        }
        return TNothing{};
    }

    static void Apply(TApplyContext& c, TNothing&) {
        const auto& alter = c.Tx.GetAlterSecret();
        if (alter.HasInheritPermissions()) { // an explicit ACL has priority
            auto& path = c.Changes.EditPath(c.PathId());
            if (const auto& acl = c.Tx.GetModifyACL().GetDiffACL()) {
                path.ApplyACL(acl);
            } else {
                SetOwnACL(path, alter.GetInheritPermissions() ? TString() : InterruptInheritanceExceptDescribe(c.Parent.GetEffectiveACL()));
            }
        }

        auto& secret = c.Changes.Edit<TSecretInfo>(c.PathId());
        auto& next = secret.CreateNextVersion()->Description;
        if (alter.HasMode()) {
            next.SetMode(alter.GetMode());
        }
        if (!alter.HasMode() || alter.HasValue()) { // the mode can change without the value
            next.SetValue(alter.GetValue());
        }
        next.SetVersion(secret.AlterVersion);
    }

    static constexpr auto OnPlan = FinishAlter;
};

struct TDropSecret {
    static constexpr TPartDesc Desc{
        .Name = "TDropSecret",
        .Type = TTxState::TxDropSecret,
        .Kind = EKind::Drop,
        .Target = NKikimrSchemeOp::EPathTypeSecret,
        .Quiet = true,
    };
    using TObject = TSecretInfo;
    using TSteps = TSecretSteps;

    static TChecked<> Check(const TCheckContext&) {
        return TNothing{};
    }

    static void Apply(TApplyContext&, TNothing&) {
    }
};

} // namespace

DECL_REQUEST_NAME(ESchemeOpCreateSecret, CreateSecret)
DECL_PART_FACTORY(CreateNewSecret, TCreateSecret)
DECL_PART_FACTORY(CreateAlterSecret, TAlterSecret)
DECL_PART_FACTORY(CreateDropSecret, TDropSecret)

ISubOperation::TPtr CreateNewSecret(TOperationId id, const TTxTransaction& tx, TOperationContext& context) {
    const auto target = TPath::Resolve(tx.GetWorkingDir(), context.SS).Child(tx.GetCreateSecret().GetName());
    if (!tx.GetReplaceIfExists() || !target.Check().IsResolved().NotDeleted().NotUnderDeleting().NotUnderOperation().IsSecret()) {
        return CreateNewSecret(id, tx);
    }
    auto alter = tx;
    alter.SetOperationType(NKikimrSchemeOp::ESchemeOpAlterSecret);
    *alter.MutableAlterSecret() = tx.GetCreateSecret();
    return CreateAlterSecret(id, alter);
}

} // namespace NKikimr::NSchemeShard
