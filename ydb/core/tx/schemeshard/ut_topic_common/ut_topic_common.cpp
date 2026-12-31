#include <ydb/core/testlib/audit_helpers/audit_helper.h>
#include <ydb/core/tx/schemeshard/ut_helpers/helpers.h>

#include <util/generic/algorithm.h>

using namespace NKikimr;
using namespace NSchemeShard;
using namespace NSchemeShardUT_Private;

Y_UNIT_TEST_SUITE(TPqGroupTests) {
    NKikimrSchemeOp::TPersQueueGroupDescription TopicWithChannels(ui32 count) {
        NKikimrSchemeOp::TPersQueueGroupDescription topic;
        topic.SetName("Topic");
        topic.SetTotalGroupCount(1);
        topic.SetPartitionPerTablet(1);
        auto* config = topic.MutablePQTabletConfig()->MutablePartitionConfig();
        config->SetLifetimeSeconds(10);
        for (ui32 i = 0; i < count; ++i) {
            config->AddExplicitChannelProfiles()->SetPoolKind("pool-kind-1");
        }
        return topic;
    }

    Y_UNIT_TEST(TopicChannelErrorsHaveReason) {
        std::vector<std::string> auditLines;
        TTestBasicRuntime runtime;
        runtime.AuditLogBackends = Tests::CreateTestAuditLogBackends(auditLines);
        TTestEnv env(runtime);
        ui64 txId = 100;

        TestCreatePQGroup(runtime, ++txId, "/MyRoot", TopicWithChannels(4).DebugString());
        env.TestWaitNotification(runtime, txId);

        const TVector<std::pair<ui32, TString>> cases = {
            {2, "ExplicitChannelProfiles has 2 channels, should be [3 .. 256]"},
            {257, "ExplicitChannelProfiles has 257 channels, should be [3 .. 256]"},
            {3, "ExplicitChannelProfiles has 3 channels, should be at least 4 (current config)"},
        };
        for (const auto& [count, reason] : cases) {
            TestAlterPQGroup(runtime, ++txId, "/MyRoot", TopicWithChannels(count).DebugString(),
                {{NKikimrScheme::StatusInvalidParameter, reason}});

            const std::string marker = "tx_id=" + std::to_string(txId);
            runtime.WaitFor("scheme audit record", [&] {
                return AnyOf(auditLines, [&](const auto& line) { return line.find(marker) != std::string::npos; });
            }, TDuration::Seconds(10));
            const auto line = Tests::FindAuditLine(auditLines, marker);
            UNIT_ASSERT_STRING_CONTAINS(line, "component=schemeshard");
            UNIT_ASSERT_STRING_CONTAINS(line, "operation=ALTER PERSISTENT QUEUE");
            UNIT_ASSERT_STRING_CONTAINS(line, "detailed_status=StatusInvalidParameter");
            UNIT_ASSERT_STRING_CONTAINS(line, "status=ERROR");
            UNIT_ASSERT_STRING_CONTAINS(line, TStringBuilder() << "reason=" << reason);
        }
    }

    Y_UNIT_TEST(RefusedRequestLeavesTopic) {
        TTestBasicRuntime runtime;
        TTestEnv env(runtime);
        ui64 txId = 100;

        const auto topic = [](const TString& name, const TString& rest) {
            return TStringBuilder() << "Name: \"" << name << "\" " << rest;
        };
        const TString create = R"(
            TotalGroupCount: 4
            PartitionPerTablet: 2
            PQTabletConfig {
                PartitionConfig { LifetimeSeconds: 10 WriteSpeedInBytesPerSecond: 100 }
                MeteringMode: METERING_MODE_RESERVED_CAPACITY
                PartitionStrategy { PartitionStrategyType: CAN_SPLIT_AND_MERGE MinPartitionCount: 1 MaxPartitionCount: 10 }
            })";
        const TString alter = R"(
            Split { Partition: 3 SplitBoundary: "\377\377" }
            Merge { Partition: 0 AdjacentPartition: 1 })";

        TestCreatePQGroup(runtime, ++txId, "/MyRoot", topic("Topic", create));
        env.TestWaitNotification(runtime, txId);

        const auto describe = [&] {
            auto result = DescribePath(runtime, "/MyRoot/Topic", true, true, true).GetPathDescription();
            SortBy(*result.MutablePersQueueGroup()->MutablePartitions(), [](const auto& p) { return p.GetPartitionId(); });
            return result.DebugString();
        };
        // The second part is refused after the first one has changed the memory.
        const auto refused = [&](TEvSchemeShard::TEvModifySchemeTransaction* first) {
            AsyncSend(runtime, TTestTxConfig::SchemeShard, CombineSchemeTransactions({
                first, DropTableRequest(txId, "/MyRoot", "NoTable")}));
            TestModificationResults(runtime, txId, {{NKikimrScheme::StatusPathDoesNotExist}});
        };

        const auto before = describe();
        refused(AlterPQGroupRequest(++txId, "/MyRoot", topic("Topic", alter)));
        UNIT_ASSERT_VALUES_EQUAL(before, describe());
        refused(CreatePQGroupRequest(++txId, "/MyRoot", topic("Other", create)));
        refused(DropPQGroupRequest(++txId, "/MyRoot", "Topic"));
        UNIT_ASSERT_VALUES_EQUAL(before, describe());

        TestAlterPQGroup(runtime, ++txId, "/MyRoot", topic("Topic", alter));
        env.TestWaitNotification(runtime, txId);
        TestCreatePQGroup(runtime, ++txId, "/MyRoot", topic("Other", create));
        env.TestWaitNotification(runtime, txId);

        const auto after = describe();
        TestDescribeResult(DescribePath(runtime, "/MyRoot"), {NLs::PQPartitionsInsideDomain(11), NLs::ShardsInsideDomain(8)});
        RebootTablet(runtime, TTestTxConfig::SchemeShard, runtime.AllocateEdgeActor());
        UNIT_ASSERT_VALUES_EQUAL(after, describe());

        TestDropPQGroup(runtime, ++txId, "/MyRoot", "Topic");
        env.TestWaitNotification(runtime, txId);
        TestDropPQGroup(runtime, ++txId, "/MyRoot", "Other");
        env.TestWaitNotification(runtime, txId);
        env.TestWaitTabletDeletion(runtime, xrange(TTestTxConfig::FakeHiveTablets, TTestTxConfig::FakeHiveTablets + 8));
        TestDescribeResult(DescribePath(runtime, "/MyRoot"), {NLs::PQPartitionsInsideDomain(0), NLs::ShardsInsideDomain(0)});
    }

    Y_UNIT_TEST(HugeAndBrokenRequestsAreRefused) {
        TTestBasicRuntime runtime;
        TTestEnv env(runtime);
        ui64 txId = 100;

        const TString config = "PQTabletConfig { PartitionConfig { LifetimeSeconds: 10 } }";
        const TString huge = "TotalGroupCount: 4294967295 PartitionPerTablet: 10 ";
        TestCreatePQGroup(runtime, ++txId, "/MyRoot", "Name: \"Topic\" " + huge + config,
            {{NKikimrScheme::StatusResourceExhausted}});
        TestCreatePQGroup(runtime, ++txId, "/MyRoot", "Name: \"Topic\" TotalGroupCount: 1 PartitionPerTablet: 10 " + config);
        env.TestWaitNotification(runtime, txId);

        TestAlterPQGroup(runtime, ++txId, "/MyRoot", "Name: \"Topic\" TotalGroupCount: 4294967295",
            {{NKikimrScheme::StatusResourceExhausted}});
        TestAlterPQGroup(runtime, ++txId, "/MyRoot", R"(
                Name: "Topic"
                PQTabletConfig {
                    PartitionConfig { LifetimeSeconds: 10 }
                    OffloadConfig { IncrementalBackup { DstPath: "/MyRoot/NoTable" } }
                }
            )", {{NKikimrScheme::StatusInvalidParameter, "Offload destination does not exist"}});
        TestAlterPQGroup(runtime, ++txId, "/MyRoot", "Name: \"Topic\" TotalGroupCount: 2");
        env.TestWaitNotification(runtime, txId);
    }
}
