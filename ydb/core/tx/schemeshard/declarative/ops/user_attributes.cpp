#include <ydb/core/tx/schemeshard/declarative/declared.h>

namespace NKikimr::NSchemeShard {

namespace {

using namespace NDecl;

// Works for any type of path, also for the root of the database.
struct TAlterUserAttributes {
    static constexpr TPartDesc Desc{
        .Name = "TAlterUserAttrs",
        .Type = TTxState::TxAlterUserAttributes,
        .Kind = EKind::Own,
    };
    // The part ends at its plan step, Done is not stored.
    using TSteps = TChain<NStep::TPlan<>>;

    static void Resolve(TCheckContext& c) {
        c.Target = TPath(c.Resolve(c.Tx.GetWorkingDir()).Dive(c.Tx.GetAlterUserAttributes().GetPathName()));
    }

    static std::optional<TRefusal> CheckRequest(const TCheckContext& c) {
        if (!c.Tx.HasAlterUserAttributes()) {
            return TRefusal{NKikimrScheme::StatusInvalidParameter, "UserAttributes are not present"};
        }
        if (!c.Tx.GetAlterUserAttributes().HasPathName()) {
            return TRefusal{NKikimrScheme::StatusInvalidParameter, "Name is not present in UserAttributes"};
        }
        return std::nullopt;
    }

    static TChecked<TUserAttributes::TPtr> Check(const TCheckContext& c) {
        const auto checks = c.Target.Check();
        checks
            .NotEmpty()
            .NotUnderDomainUpgrade()
            .IsAtLocalSchemeShard()
            .IsResolved()
            .NotDeleted()
            .NotUnderOperation();
        if (checks) {
            if (c.Target->IsCdcStream()) {
                checks.IsInsideCdcStreamPath();
            } else {
                checks.IsCommonSensePath(); // forbid implementation tables and topics
            }
        }
        if (!checks) {
            return TRefusal::From(checks);
        }

        const auto& patch = c.Tx.GetAlterUserAttributes();
        const bool omitsBackup = AnyOf(patch.GetUserAttributes(), [](const auto& attr) {
            return attr.GetKey() == ATTR_OMIT_BACKUP && attr.HasValue();
        });
        if (omitsBackup && c.Target->IsLikeDirectory()) {
            return TRefusal{NKikimrScheme::StatusInvalidParameter, TStringBuilder() << "UserAttributes: attribute '" << ATTR_OMIT_BACKUP
                << "' is not supported on directory-like objects"};
        }

        auto attrs = c.Target->UserAttrs->CreateNextVersion();
        if (TString error; !attrs->ApplyPatch(EUserAttributesOp::AlterUserAttrs, patch, error) || !attrs->CheckLimits(error)) {
            return TRefusal{NKikimrScheme::StatusInvalidParameter, error};
        }
        return attrs;
    }

    static void Apply(TApplyContext& c, TUserAttributes::TPtr& attrs) {
        const auto id = c.PathId();
        c.Changes.LockPath(id, NKikimrSchemeOp::EPathStateAlter);
        c.CreateTx(Desc.Type, id);
        c.Changes.OnUndo([id](TSchemeShard& ss) { ss.PathsById.at(id)->UserAttrs->AlterData.Reset(); });
        c.Target->UserAttrs->AlterData = attrs;
        c.Changes.Rows([id](TSchemeShard& ss, NIceDb::TNiceDb& db) { ss.PersistAlterUserAttributes(db, id); });
    }

    static void OnPlan(TStepContext& c) {
        const auto id = c.PathId();
        c.Changes.Rows([id](TSchemeShard& ss, NIceDb::TNiceDb& db) { ss.ApplyAndPersistUserAttrs(db, id); });
        c.Changes.Publish(id);
        c.Operation.OnComplete.UpdateTenants({id});
    }
};

} // namespace

DECL_PART_FACTORY(CreateAlterUserAttrs, TAlterUserAttributes)

} // namespace NKikimr::NSchemeShard
