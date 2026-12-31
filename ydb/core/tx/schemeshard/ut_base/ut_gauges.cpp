#include <ydb/core/testlib/actors/block_events.h>
#include <ydb/core/tx/schemeshard/ut_helpers/helpers.h>
#include <ydb/core/tx/schemeshard/ut_helpers/schemeshard_counters.h>

using namespace NKikimr;
using namespace NSchemeShard;
using namespace NSchemeShardUT_Private;

Y_UNIT_TEST_SUITE(TSchemeShardGaugesTest) {

    Y_UNIT_TEST_FLAG(RestartWhileDropping, Force) {
        TTestBasicRuntime runtime;
        TTestEnv env(runtime);
        ui64 txId = 100;

        TestCreateIndexedTable(runtime, ++txId, "/MyRoot", R"(
            TableDescription {
                Name: "Table"
                Columns { Name: "key" Type: "Uint64" DefaultFromSequence: "Sequence" }
                Columns { Name: "value" Type: "Utf8" }
                KeyColumnNames: ["key"]
            }
            IndexDescription { Name: "Index" KeyColumnNames: ["value"] }
            SequenceDescription { Name: "Sequence" }
        )");
        env.TestWaitNotification(runtime, txId);
        TestCreateView(runtime, ++txId, "/MyRoot", R"(Name: "View" QueryText: "SELECT 1")");
        env.TestWaitNotification(runtime, txId);
        TestCreatePQGroup(runtime, ++txId, "/MyRoot", R"(
            Name: "Topic"
            TotalGroupCount: 1
            PartitionPerTablet: 1
            PQTabletConfig { PartitionConfig { LifetimeSeconds: 10 } }
        )");
        env.TestWaitNotification(runtime, txId);
        TestCreateOlapStore(runtime, ++txId, "/MyRoot", R"(
            Name: "Store"
            ColumnShardCount: 1
            SchemaPresets {
                Name: "default"
                Schema {
                    Columns { Name: "key" Type: "Timestamp" NotNull: true }
                    KeyColumnNames: "key"
                }
            }
        )");
        env.TestWaitNotification(runtime, txId);

        const auto check = [&](bool alive, const char* when) {
            const std::pair<const char*, ui64> gauges[] = {
                {"Tables", 2}, {"TableIndexes", 1}, {"Sequences", 1}, {"ViewCount", 1}, {"PqGroups", 1}, {"OlapStores", 1},
            };
            for (const auto& [name, count] : gauges) {
                UNIT_ASSERT_VALUES_EQUAL_C(GetSimpleCounter(runtime, TStringBuilder() << "SchemeShard/" << name), alive ? count : 0, name << " " << when);
            }
        };
        const auto restart = [&] {
            RebootTablet(runtime, TTestTxConfig::SchemeShard, runtime.AllocateEdgeActor());
        };

        check(true, "after create");
        restart();
        check(true, "after restart");

        TBlockEvents<TEvTxProcessing::TEvPlanStep> plan(runtime);
        TVector<ui64> drops;
        if (Force) {
            for (const auto* name : {"Table", "View", "Topic", "Store"}) {
                const auto id = DescribePath(runtime, TStringBuilder() << "/MyRoot/" << name).GetPathDescription().GetSelf().GetPathId();
                TestForceDropUnsafe(runtime, ++txId, id);
                drops.push_back(txId);
            }
        } else {
            TestDropTable(runtime, ++txId, "/MyRoot", "Table");
            drops.push_back(txId);
            TestDropView(runtime, ++txId, "/MyRoot", "View");
            drops.push_back(txId);
            TestDropPQGroup(runtime, ++txId, "/MyRoot", "Topic");
            drops.push_back(txId);
            TestDropOlapStore(runtime, ++txId, "/MyRoot", "Store");
            drops.push_back(txId);
        }
        restart();
        check(true, "after restart in the middle of a drop");

        plan.Stop().Unblock();
        env.TestWaitNotification(runtime, drops);
        check(false, "after drop");
        restart();
        check(false, "after drop and restart");
    }

}
