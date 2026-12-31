#include <ydb/core/tx/schemeshard/declarative/declared.h>

#include <ydb/core/resource_pools/resource_pool_settings.h>

namespace NKikimr::NSchemeShard {

namespace {

using namespace NDecl;
using TPoolSettings = NKikimr::NResourcePool::TPoolSettings;

constexpr ui64 MaxPropertiesSize = 2_MB;
constexpr double MaxTotalCpuGuarantee = 100;
constexpr double CpuGuaranteeEpsilon = 1e-9;

double CpuGuarantee(const TResourcePoolInfo& pool) {
    return TPoolSettings(pool.Properties.GetProperties()).TotalCpuGuaranteePercentPerNode;
}

void CheckPoolParent(const TCheckContext&, const TPath::TChecker& checks) {
    checks
        .NotUnderDomainUpgrade()
        .IsAtLocalSchemeShard()
        .IsResolved()
        .NotDeleted()
        .NotUnderDeleting()
        .IsCommonSensePath()
        .IsLikeDirectory();
}

TRefusal BadPool(const TString& reason) {
    return {NKikimrScheme::StatusSchemeError, reason};
}

// Checks the new state of a pool. PathId is empty for a new pool.
TChecked<TResourcePoolInfo::TPtr> CheckPool(const TCheckContext& c, const TPathId& pathId, TResourcePoolInfo::TPtr old) {
    if (c.SS.IsServerlessDomain(c.Resolve(c.SS.RootPathId())) && !c.SS.EnableResourcePoolsOnServerless) {
        return TRefusal{NKikimrScheme::StatusPreconditionFailed,
            "Resource pools are disabled for serverless domains. Please contact your system administrator to enable it"};
    }
    const auto poolsDir = JoinPath({c.Parent.GetDomainPathString(), ".metadata/workload_manager/pools"});
    if (c.Parent.PathString() != poolsDir) {
        return BadPool(TStringBuilder() << "Resource pools shoud be placed in " << poolsDir);
    }

    const auto& wanted = c.Tx.GetCreateResourcePool().GetProperties();
    if (const ui64 size = wanted.ByteSizeLong(); size > MaxPropertiesSize) {
        return BadPool(TStringBuilder() << "Maximum size of properties must be less or equal equal to " << MaxPropertiesSize << " but got " << size);
    }

    auto pool = MakeIntrusive<TResourcePoolInfo>();
    pool->AlterVersion = old ? old->AlterVersion + 1 : 1;
    pool->Properties = wanted;
    if (old) {
        for (const auto& [name, value] : old->Properties.GetProperties()) {
            pool->Properties.MutableProperties()->insert({name, value}); // keeps the new value
        }
    }
    if (auto error = TPoolSettings(pool->Properties.GetProperties()).Validate()) {
        return BadPool(TStringBuilder() << "Invalid resource pool settings: " << error);
    }

    if (double total = CpuGuarantee(*pool); total > 0) {
        for (const auto& [_, siblingId] : c.Parent.Base()->GetChildren()) {
            const auto sibling = c.SS.ResourcePools.Value(siblingId, nullptr);
            if (sibling && siblingId != pathId && !c.SS.PathsById.at(siblingId)->Dropped()) {
                total += std::max(CpuGuarantee(*sibling), 0.0);
            }
        }
        if (total > MaxTotalCpuGuarantee + CpuGuaranteeEpsilon) {
            return BadPool(TStringBuilder() << "Invalid resource pool settings: total_cpu_guarantee_percent_per_node of all resource pools is "
                << total << ", that exceeds " << MaxTotalCpuGuarantee);
        }
    }
    return pool;
}

using TMetadataSteps = TChain<NStep::TPlan<>, NStep::TDone>;

struct TCreateResourcePool {
    static constexpr TPartDesc Desc{
        .Name = "TCreateResourcePool",
        .Type = TTxState::TxCreateResourcePool,
        .Kind = EKind::Create,
        .Target = NKikimrSchemeOp::EPathTypeResourcePool,
    };
    using TObject = TResourcePoolInfo;
    using TSteps = TMetadataSteps;

    static TString Name(const TTxTransaction& tx) {
        return tx.GetCreateResourcePool().GetName();
    }

    static constexpr auto ParentRule = CheckPoolParent;

    static TChecked<TResourcePoolInfo::TPtr> Check(const TCheckContext& c) {
        return CheckPool(c, InvalidPathId, nullptr);
    }

    static void Apply(TApplyContext& c, TResourcePoolInfo::TPtr& pool) {
        c.Changes.Create(c.PathId(), pool);
    }
};

struct TAlterResourcePool {
    static constexpr TPartDesc Desc{
        .Name = "TAlterResourcePool",
        .Type = TTxState::TxAlterResourcePool,
        .Kind = EKind::Alter,
        .Target = NKikimrSchemeOp::EPathTypeResourcePool,
    };
    using TObject = TResourcePoolInfo;
    using TSteps = TMetadataSteps;

    static TString Name(const TTxTransaction& tx) {
        return tx.GetCreateResourcePool().GetName();
    }

    static constexpr auto ParentRule = CheckPoolParent;

    static TChecked<TResourcePoolInfo::TPtr> Check(const TCheckContext& c) {
        return CheckPool(c, c.Target->PathId, c.SS.ResourcePools.at(c.Target->PathId));
    }

    static void Apply(TApplyContext& c, TResourcePoolInfo::TPtr& pool) {
        c.Changes.Replace(c.PathId(), pool);
        c.Changes.Publish(c.PathId()); // the new value is in force from here
    }
};

struct TDropResourcePool {
    static constexpr TPartDesc Desc{
        .Name = "TDropResourcePool",
        .Type = TTxState::TxDropResourcePool,
        .Kind = EKind::Drop,
        .Target = NKikimrSchemeOp::EPathTypeResourcePool,
    };
    using TObject = TResourcePoolInfo;
    using TSteps = TMetadataSteps;

    static TChecked<> Check(const TCheckContext&) {
        return TNothing{};
    }

    static void Apply(TApplyContext&, TNothing&) {
    }
};

} // namespace

DECL_REQUEST_NAME(ESchemeOpCreateResourcePool, CreateResourcePool)
DECL_PART_FACTORY(CreateNewResourcePool, TCreateResourcePool)
DECL_PART_FACTORY(CreateAlterResourcePool, TAlterResourcePool)
DECL_PART_FACTORY(CreateDropResourcePool, TDropResourcePool)

} // namespace NKikimr::NSchemeShard
