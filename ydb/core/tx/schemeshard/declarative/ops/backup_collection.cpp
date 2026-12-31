#include <ydb/core/tx/schemeshard/declarative/declared.h>
#include <ydb/core/tx/schemeshard/declarative/rules.h>

#include <ydb/core/base/appdata.h>

namespace NKikimr::NSchemeShard {

namespace {

using namespace NDecl;

struct TCreateBackupCollection {
    static constexpr TPartDesc Desc{
        .Name = "TCreateBackupCollection",
        .Type = TTxState::TxCreateBackupCollection,
        .Kind = EKind::Create,
        .Target = NKikimrSchemeOp::EPathTypeBackupCollection,
    };
    using TObject = TBackupCollectionInfo;
    using TSteps = TChain<NStep::TPlan<>, NStep::TDone>;

    // The name can be an absolute path. A single part stays as it is: a slash at an end is not a valid name.
    static void Resolve(TCheckContext& c) {
        const auto& name = c.Tx.GetCreateBackupCollection().GetName();
        const TPathSplitUnix split(name);
        c.Parent = split.IsAbsolute && split.size() > 1
            ? c.Resolve("/" + JoinRange("/", split.begin(), split.end() - 1))
            : c.Resolve(c.Tx.GetWorkingDir());
        c.Target = c.Parent.Child(split.size() > 1 ? TString(split.back()) : name);
    }

    static std::optional<TRefusal> CheckRequest(const TCheckContext& c) {
        if (!AppData()->FeatureFlags.GetEnableBackupService()) {
            return TRefusal{NKikimrScheme::StatusPreconditionFailed,
                "Backup collections are disabled. Please contact your system administrator to enable it"};
        }
        if (c.Tx.GetCreateBackupCollection().GetName().empty()) {
            return TRefusal{NKikimrScheme::StatusInvalidParameter, "Backup collection name cannot be empty"};
        }
        return std::nullopt;
    }

    static void TargetRule(const TCheckContext& c, const TPath::TChecker& checks) {
        CheckNewName(c, checks, {Desc.Target}, false);
        if (checks) {
            checks
                .IsValidLeafName(c.UserToken)
                .DepthLimit()
                .PathsLimit()
                .DirChildrenLimit()
                .IsValidACL(c.Tx.GetModifyACL().GetDiffACL());
        }
    }

    static TChecked<> Check(const TCheckContext& c) {
        const auto dir = JoinPath({c.Parent.GetDomainPathString(), ".backups/collections"});
        if (const TPathSplitUnix split(c.Tx.GetCreateBackupCollection().GetName()); split.size() > 1 && !split.IsAbsolute) {
            return TRefusal{NKikimrScheme::StatusSchemeError, "Backup collections must be placed directly in " + dir};
        }
        if (c.Parent.PathString() != dir) {
            return TRefusal{NKikimrScheme::StatusSchemeError, "Backup collections must be placed in " + dir};
        }
        return TNothing{};
    }

    static void Apply(TApplyContext& c, TNothing&) {
        const auto collection = TBackupCollectionInfo::Create(c.Tx.GetCreateBackupCollection());
        c.Changes.Create(c.PathId(), collection);
        c.Changes.OnUndo([before = c.SS.TableInBackupCollections](TSchemeShard& ss) { ss.TableInBackupCollections = before; });
        c.SS.RegisterBackupCollectionTables(collection);
    }
};

} // namespace

DECL_REQUEST_NAME(ESchemeOpCreateBackupCollection, CreateBackupCollection)
DECL_PART_FACTORY(CreateNewBackupCollection, TCreateBackupCollection)

} // namespace NKikimr::NSchemeShard
