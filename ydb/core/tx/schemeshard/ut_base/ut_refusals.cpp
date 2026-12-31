#include <ydb/core/tx/schemeshard/ut_helpers/helpers.h>

using namespace NKikimr;
using namespace NSchemeShard;
using namespace NSchemeShardUT_Private;

Y_UNIT_TEST_SUITE(TSchemeShardRefusalsTest) {

    NKikimrScheme::TEvModifySchemeTransactionResult GrabResult(TTestActorRuntime& runtime, ui64 txId) {
        TAutoPtr<IEventHandle> handle;
        TEvSchemeShard::TEvModifySchemeTransactionResult* event = nullptr;
        do {
            event = runtime.GrabEdgeEvent<TEvSchemeShard::TEvModifySchemeTransactionResult>(handle);
            UNIT_ASSERT(event);
        } while (event->Record.GetTxId() != txId);
        return event->Record;
    }

    void CreateTable(TTestActorRuntime& runtime, TTestEnv& env, ui64 txId, const TString& name) {
        TestCreateTable(runtime, txId, "/MyRoot", TStringBuilder() << "Name: \"" << name << "\"" << R"(
            Columns { Name: "key" Type: "Uint64" }
            Columns { Name: "value" Type: "Utf8" }
            KeyColumnNames: ["key"]
        )");
        env.TestWaitNotification(runtime, txId);
    }

    Y_UNIT_TEST_FLAG(AlterTableWithoutInfo, DropColumn) {
        TTestBasicRuntime runtime;
        TTestEnv env(runtime);
        ui64 txId = 100;
        const TString change = DropColumn ? R"(DropColumns { Name: "value" })" : R"(Columns { Name: "extra" Type: "Utf8" })";
        const auto alter = [&](const TString& name) {
            return TStringBuilder() << "Name: \"" << name << "\" " << change;
        };

        CreateTable(runtime, env, ++txId, "Dropped");
        TestDropTable(runtime, ++txId, "/MyRoot", "Dropped");
        env.TestWaitNotification(runtime, txId);
        TestAlterTable(runtime, ++txId, "/MyRoot", alter("Dropped"), {NKikimrScheme::StatusPathDoesNotExist});

        CreateTable(runtime, env, ++txId, "Source");
        AsyncMoveTable(runtime, ++txId, "/MyRoot/Source", "/MyRoot/Target");
        AsyncAlterTable(runtime, ++txId, "/MyRoot", alter("Target"));
        TestModificationResult(runtime, txId - 1, NKikimrScheme::StatusAccepted);
        TestModificationResult(runtime, txId, NKikimrScheme::StatusMultipleModifications);
        env.TestWaitNotification(runtime, txId - 1);
    }

    Y_UNIT_TEST(LockNamesCreateTx) {
        TTestBasicRuntime runtime;
        TTestEnv env(runtime);
        ui64 txId = 100;

        const ui64 createTxId = ++txId;
        AsyncCreateTable(runtime, createTxId, "/MyRoot", R"(
            Name: "Table"
            Columns { Name: "key" Type: "Uint64" }
            KeyColumnNames: ["key"]
        )");
        AsyncLock(runtime, ++txId, "/MyRoot", "Table");
        const auto created = GrabResult(runtime, createTxId);
        const auto refused = GrabResult(runtime, txId);
        UNIT_ASSERT_VALUES_EQUAL(refused.GetStatus(), NKikimrScheme::StatusMultipleModifications);
        UNIT_ASSERT_VALUES_EQUAL(refused.GetPathCreateTxId(), createTxId);
        UNIT_ASSERT_VALUES_EQUAL(refused.GetPathId(), created.GetPathId());
        env.TestWaitNotification(runtime, createTxId);
    }

    Y_UNIT_TEST(RequestWithoutName) {
        TTestBasicRuntime runtime;
        TTestEnv env(runtime);
        ui64 txId = 100;

        TestAlterKesus(runtime, ++txId, "/MyRoot", "Config { self_check_period_millis: 1234 }", {NKikimrScheme::StatusInvalidParameter});
    }

    Y_UNIT_TEST(BackupCollectionNameWithSlash) {
        TTestBasicRuntime runtime;
        TTestEnv env(runtime, TTestEnvOptions().EnableBackupService(true));
        ui64 txId = 100;

        TestMkDir(runtime, ++txId, "/MyRoot", ".backups/collections");
        env.TestWaitNotification(runtime, txId);
        for (const TString name : {"/x", "x/"}) {
            TestCreateBackupCollection(runtime, ++txId, "/MyRoot/.backups/collections", TStringBuilder() << "Name: \"" << name << "\"" << R"(
                ExplicitEntryList { Entries { Type: ETypeTable Path: "/MyRoot/Table" } }
                Cluster {}
            )", {NKikimrScheme::StatusSchemeError});
        }
    }
}
