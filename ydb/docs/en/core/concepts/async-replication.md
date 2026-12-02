# Asynchronous Replication

Asynchronous replication allows for synchronizing data between {{ ydb-short-name }} [databases](glossary.md#database) in near real time. It can also be used for data migration between databases with minimal downtime for applications interacting with these databases. Such databases can be located in the same {{ ydb-short-name }} [cluster](glossary.md#cluster) as well as in different clusters.

## Overview {#how-it-works}

Asynchronous replication is based on [Change Data Capture](cdc.md) and operates on logical data. The following diagram illustrates the replication process:

```mermaid
sequenceDiagram
  participant dst as Target
  participant src as Source
  participant s3 as S3-compatible storage

  Note over dst,src: Initialization
  dst->>dst: Creating an asynchronous replication instance
  dst->>src: Creating changefeeds

  Note over dst,src: Initial synchronization
  alt Initial scan
    dst->>dst: Creating replica objects
    loop Reading initial data
      dst->>src: Request to get data
      src->>dst: Data from changefeeds
    end
  else Backup and restore
    src->>s3: Creating a backup
    s3->>dst: Restoring tables and data
    dst->>dst: Attaching restored tables to replication
  end

  Note over dst,src: Change data replication
  loop
    dst->>src: Request to get data
    src->>dst: Data
  end
```

As shown in the diagram above, asynchronous replication involves two databases:

1. **Source**. A database with [replicated objects](glossary.md#replicated-object).
2. **Target**. A database where an [asynchronous replication instance](glossary.md#async-replication-instance) and [replica objects](glossary.md#replica-object) will be created.

Asynchronous replication consists of the following stages:

* [Initialization](#init)
* [Initial synchronization](#initial-sync)
* [Change data replication](#replication-of-changes)

### Initialization {#init}

Initialization of asynchronous replication includes the following steps:

* Creating an asynchronous replication instance on the target database using the [CREATE ASYNC REPLICATION](../yql/reference/syntax/create-async-replication.md) YQL expression.
* Establishing a connection with the source database. The target database connects to the source using the [connection parameters](../yql/reference/syntax/create-async-replication.md#params) specified during the creation of the asynchronous replication instance.

{% note info %}

The user account that is used to connect to the source database must have the following [permissions](../security/short-access-control-notation.md#access-rights):

* Read permissions for schema objects and directory objects
* Create, update, delete, and read permissions for changefeeds

{% endnote %}

* [Changefeeds](glossary.md#changefeed) are created automatically on the source for the specified set of source objects.
* If the initial scan is enabled, [replica objects](glossary.md#replica-object) are created automatically on the target. With synchronization using backup and restore, the target tables are restored from a backup first and then attached to replication.

{% note info %}

Replica objects are created or attached using the account that created the asynchronous replication instance.

When replica objects are created automatically (`INITIAL_SCAN = TRUE`), access rights are not copied from the source to the target. When initial synchronization uses backup and restore, access rights may be restored from the backup, depending on its contents and the import settings. For more information about access rights, see the [reference](../security/short-access-control-notation.md#access-rights).

{% endnote %}

### Initial Synchronization {#initial-sync}

Initial synchronization transfers the existing source data to the target before proceeding to change data replication. The synchronization method is selected with the [INITIAL_SCAN](../yql/reference/syntax/create-async-replication.md#params) parameter when creating the replication instance.

#### Initial Scan {#initial-scan}

With `INITIAL_SCAN = TRUE`, replication automatically creates the target tables and transfers the source data through changefeeds. This is the standard synchronization method. If the parameter is omitted, the server setting is used; the initial scan is enabled by default.

During the [initial table scan](cdc.md#initial-scan) the source data is exported to changefeeds. The target runs [consumers](datamodel/topic.md#consumer) that read the source data from the changefeeds and write it to replicas.

You can get the progress of the initial table scan from the [description](../reference/ydb-cli/commands/scheme-describe.md) of the asynchronous replication instance.

#### Synchronization Using Backup and Restore {#export-import-sync}

With `INITIAL_SCAN = FALSE`, the initial data is transferred using server-side [backup to S3](../reference/ydb-cli/export-import/export-s3.md) and [restore from S3](../reference/ydb-cli/export-import/import-s3.md) operations. This method uses the backup mechanism to transfer large datasets.

Replication is created in the `PAUSED` state and prepares changefeeds without an initial scan. After all changefeeds are ready, the user creates a backup of the source tables and restores them on the target. Changes on the source accumulate in the changefeeds during the transfer. The target tables are not attached to replication at this stage.

After the restore is complete, the user switches replication to `STANDBY` using [ALTER ASYNC REPLICATION](../yql/reference/syntax/alter-async-replication.md). The target checks the restored table schemas, attaches the tables as replica objects, and starts applying accumulated changes. Attached tables become read-only.

To ensure data completeness, changefeeds must be ready before the backup is created, and accumulated records must remain available until their processing is acknowledged. The availability period is set with the [AVAILABILITY_PERIOD](#availability-period) parameter. For the procedure and checks, see the [guide to initial synchronization using backup and restore](../devops/async-replication-initial-sync.md).

#### Choosing an Initial Synchronization Method {#initial-sync-comparison}

Both methods require reading the source data and writing it to the target. Their additional costs differ:

| Cost | [Initial scan](#initial-scan) | [Backup and restore](#export-import-sync) |
| --- | --- | --- |
| Data processing | Each source row is serialized into a CDC message, written to a changefeed, read, and applied on the target | Data is exported and imported by server-side operations; only changes pass through CDC |
| Temporary storage | Initial data and changes are stored in changefeeds according to the [availability period](#availability-period) | A consistent copy of the tables in the source and a backup in S3 are required; changefeeds store changes according to the availability period |
| Network transfer | Initial data is transferred from the source changefeeds to the target | Data is transferred from the source to S3 and then from S3 to the target; export compression can reduce the transfer volume |
| Setup and operation | Synchronization starts automatically when replication is created | Requires S3 storage, separate backup and restore operations, checking their completion, and starting replication |

An initial scan is simpler to set up and suits small datasets. For large datasets, backup and restore can reduce the cost of processing the initial data through CDC, but require additional storage and S3 operations. Actual costs and duration depend on data volume, the rate of changes, cluster resources, compression, and the terms of S3 usage.

### Change Data Replication {#replication-of-changes}

After initial synchronization, consumers continue reading changes from the source and writing them to replica objects.

Each change data block has its *creation time* ($created\_at$). Consumers track the *reception time* of the change data ($received\_at$). Thus, you can use the following formula to calculate the *replication lag*:

$$
replication\_lag = received\_at - created\_at
$$

You can also get the replication lag from the [description](../reference/ydb-cli/commands/scheme-describe.md) of the asynchronous replication instance with the `--stats` option. If a consumer stops, loses its session, or does not report fresh statistics for 60 seconds, the lag value becomes unavailable. A missing value means that the lag is unknown, not zero.

## Storing Changes in the Source {#availability-period}

The [AVAILABILITY_PERIOD](../yql/reference/syntax/create-async-replication.md#params) parameter determines how long changefeeds retain messages whose processing has not yet been acknowledged by replication. It is set when replication is created and cannot be changed using `ALTER ASYNC REPLICATION`.

The default value is `'UNLIMITED'`: unacknowledged messages are retained until their processing is acknowledged. To limit the availability period, specify a positive interval, for example, `Interval('PT48H')`.

Regardless of the selected availability period, messages in the topic are deleted almost immediately after the consumer acknowledges their processing, freeing up space in the source and reducing the cost of storing changes that have already been processed. The `AVAILABILITY_PERIOD` parameter protects only unacknowledged messages from deletion.

| Condition | Unlimited: `'UNLIMITED'` | Finite period: for example, `Interval('PT48H')` |
| --- | --- | --- |
| Extended downtime or lag | Unacknowledged messages are retained regardless of their age | Unacknowledged messages may be deleted after the specified period expires |
| Storage usage in the source | Accumulated messages can keep growing in volume as long as replication does not acknowledge processing | The age of messages retained for replication is limited by the specified period |
| Initial transfer using a backup | No age limit for accumulated changes; enough storage space must be provided | Export, import, and processing of accumulated changes must fit within the selected period |
| What to monitor | Free space in the source and replication lag | Replication lag and the time remaining before the availability period expires |

The availability period applies to the age of messages, not the duration of the current downtime. The `PAUSED` state does not suspend this period. If required messages have already been deleted, initial synchronization must be repeated to restore data completeness.

With `'UNLIMITED'`, replication uses an [important consumer](datamodel/topic.md#important-consumer). With a finite period, it uses a consumer with a specified [message availability period](datamodel/topic.md#availability-period-consumer). This allows unacknowledged messages to be retained longer than the [topic message retention period](datamodel/topic.md#retention-time).

## Schema Synchronization {#schema-sync}

{% if feature_flags.enable_async_replication_schema_sync == false %}
{% note warning "Experimental feature" %}

This feature is under development and is disabled by default by the [`enable_async_replication_schema_sync`](../reference/configuration/feature_flags.md) flag. Its behavior may change without backward compatibility, and the feature may never become generally available. Enabling the flag may cause errors, cluster instability, or make it impossible to change the YDB version. Do not enable this flag in production clusters. [Learn more](../reference/configuration/feature_flags.md#experimental).

{% endnote %}
{% endif %}

By default, the set of replicated tables is fixed when an asynchronous replication instance is created: a table created in a replicated directory later is not replicated. Schema synchronization removes this limitation for the replication of a [directory](datamodel/dir.md) or of a whole database: the replication follows the set of [row-oriented tables](datamodel/table.md#row-oriented-tables) under it in the source.

* A table created in the source later joins the replication. Its replica is created in the target together with the table's secondary indexes and filled by an [initial scan](#initial-scan). After that, changes are replicated as for any other table.
* A table dropped in the source is dropped in the target together with its indexes.
* A table dropped and created again under the same name is replaced: the old replica is dropped, and the new table joins with an initial scan. The replica does not mix rows of the old table with rows of the new one.

Only row-oriented tables and their indexes are replicated. Directories are created in the target as parents of tables and are not replicated as objects: an empty directory is not created in the target, and a directory emptied in the source is not removed from the target. Other objects under the source path, such as topics, views, or nested databases, are not replicated. They are listed in the [replication description](#schema-sync-describe).

### Enabling Schema Synchronization {#schema-sync-enable}

Schema synchronization has no YQL parameter. It is controlled by two [feature flags](../reference/configuration/feature_flags.md#configuration) of the target cluster: `enable_async_replication_schema_sync` and `enable_async_replication_schema_changes`. The second flag makes changefeeds carry schema changes of a table, which schema synchronization uses to follow its indexes.

Whether a replication uses schema synchronization is decided by [CREATE ASYNC REPLICATION](../yql/reference/syntax/create-async-replication.md) and stored in the replication instance. A replication gets schema synchronization if all of the following conditions are met:

* Both flags are enabled in the target cluster when the instance is created.
* Every source path (`remote_path`) is a directory or a database.
* `CONSISTENCY_LEVEL` is `ROW` (the default). [Global data consistency](#consistency-level-global) with schema synchronization is not supported in the current version.
* `INITIAL_SCAN` is `TRUE` (the default). A table that joins later is always filled by an initial scan, so [synchronization using backup and restore](#export-import-sync) cannot be combined with schema synchronization in the current version.

Otherwise, the replication is created as before, with a fixed set of tables. Changing the flags later does not affect existing replications. If a source path turns out to be a table, the replication switches to the fixed set of tables at its first round.

The following statement creates replication of the `original_dir` directory. If the conditions above are met, tables created in `original_dir` and its subdirectories later are replicated too:

```yql
CREATE ASYNC REPLICATION my_replication_for_dir
FOR original_dir AS replica_dir
WITH (
    CONNECTION_STRING = 'grpcs://example.com:2135/?database=/Root/another_database',
    TOKEN_SECRET_PATH = 'my_secret'
);
```

To check whether a replication uses schema synchronization, [describe](#schema-sync-describe) it: the description of such a replication contains the `Schema sync` section.

### How Schema Synchronization Works {#schema-sync-how-it-works}

The target polls the source at a fixed interval. One poll is called a *round*:

1. The target reads the description of the source database. If the source reports the database schema version and the version has not changed since the last round, nothing has to be done: the round ends. An idle source costs one request per round.
2. Otherwise, the target lists every directory under the source paths and compares the tables it finds with the tables it already replicates. New tables join the replication, and tables that are gone are dropped.

In addition, the source paths are listed at regular intervals whatever the version says. The source paths are also listed in every round if the source does not report the database schema version (for example, an older {{ ydb-short-name }} version), if the replication account has no permission to describe the source database, or if a source path is a nested database.

The intervals are set in the `replication_config` section of the target cluster configuration:

| Parameter | Default value | Description |
| --- | --- | --- |
| `schema_sync_poll_interval_seconds` | `60` | Interval between rounds, in seconds |
| `schema_sync_walk_interval_seconds` | `600` | Maximum interval between listings of the source paths, in seconds |

A table created in the source joins the replication within one poll interval, and its replica becomes complete after the initial scan. A table dropped in the source is usually noticed within seconds, when its changefeed stops. Its replica is dropped once the table is missing from two consecutive listings and the source confirms that the table does not exist, usually within one poll interval. A short listing failure therefore does not drop a replica.

The state of schema synchronization is stored in the target and survives restarts. If a round fails, for example, because the source is unavailable or a source path has been deleted, nothing is created or dropped: the error is shown in the replication description, and the next round tries again. If a table cannot join, for example, because a table not created by this replication already exists at the replica path, that table gets the `Blocked` state and is retried by later rounds. The existing table in the target is not modified, and the other tables continue to be replicated.

When replication is paused (`STATE = 'PAUSED'`), rounds stop and new tables do not join until replication is resumed. After replication is [completed](#done) or [dropped](#drop), the set of tables is no longer followed.

### Schema Synchronization Restrictions {#schema-sync-restrictions}

* A replicated table and its indexes cannot be renamed in the source, because a table with a changefeed cannot be moved, and neither can an index under a changefeed. With schema synchronization, every new table under a source path gets a changefeed within one poll interval. Migrations that create a new table and then swap it with an existing one by renaming fail at the swap. A table renamed before it joined the replication is treated as a new table under the new name.
* Changing column default values or `NOT NULL` constraints is refused for every table that joined the replication, because the changefeed cannot pass these changes to the replica. See [Restrictions](#restrictions).
* Adding a unique or asynchronous secondary index to a replicated table puts replication into the [error state](#error-handling): replicating the addition of such indexes is not supported in the current version. A synchronous secondary index added later is built in the target and filled by an initial scan of its own.
* Vector and full-text indexes added to a table after it joined the replication are not replicated in the current version. They are listed in the replication description as not replicated.
* Changing the source endpoint or database of the replication with `ALTER ASYNC REPLICATION` is refused. All tables of another database would look like tables dropped and created again, and their replicas would be dropped. Credentials can be changed.
* The owner, [access rights](../security/short-access-control-notation.md#access-rights), and user attributes of source objects are not copied. Replicas are created by the account that created the replication instance.
* Topics and other object types are not followed in the current version.

{% note warning %}

A table dropped in the source is dropped in the target together with its data. To keep a copy of the data, [complete](#done) or [drop](#drop) the replication before dropping tables in the source.

{% endnote %}

### Schema Synchronization Status {#schema-sync-describe}

The description of a replication instance with schema synchronization contains the `Schema sync` section. To get it, run [ydb scheme describe](../reference/ydb-cli/commands/scheme-describe.md) for the replication instance:

```bash
ydb scheme describe my_replication_for_dir
```

Example output fragment:

```text
Schema sync:
  Initial round: done
  Last round: 2026-12-02T10:15:00Z
  Last walk: 2026-12-02T10:10:00Z
  Objects: 12

Not replicated:
  original_dir/events_topic
```

Where:

* `Initial round`: `done` once the first round, which takes in the tables existing at creation, has completed; `pending` before that.
* `Last round`: end time of the last complete round.
* `Last walk`: end time of the last round that listed the source paths.
* `Objects`: number of tracked tables, including the replicated ones.
* `Round issues`: why the last round failed. Shown only if it failed.
* `Objects not active`: a table of tracked tables that are not replicated at the moment, with their source path, replica path, state, and issues. Shown only if there are such tables. The states are:
    * `Pending`: the table is waiting to join, or waiting for the replica of an earlier table with the same name to be dropped.
    * `Blocked`: the table could not join; a later round tries again. The `Issues` column gives the reason.
    * `Dropping`: the table is gone from the source, and its replica is being dropped.
* `Not replicated`: source paths under the source paths that are not replicated: objects of other types, nested databases, and indexes of types that are not replicated. Paths are given relative to the source database.

## Restrictions {#restrictions}

* Without [schema synchronization](#schema-sync), the set of replicated objects is fixed when {{ ydb-short-name }} creates an asynchronous replication instance: changefeeds are created only for the tables that exist at that moment. A table created in a replicated directory later is not replicated, and dropping a replicated table in the source puts replication into the [error state](#error-handling).
* {{ ydb-short-name }} supports the following types of replicated objects:

  * [row-based tables](datamodel/table.md#row-oriented-tables), including those with synchronous secondary indexes (unique indexes are supported; vector indexes are excluded)
  * [directories](datamodel/dir.md)

    {{ ydb-short-name }} will replicate all row-based tables that are located in the given directories and subdirectories at the time the asynchronous replication instance is created. With [schema synchronization](#schema-sync), tables created in them later are replicated too.

* Column changes in the source tables depend on the `enable_async_replication_schema_changes` [feature flag](../reference/configuration/feature_flags.md) of the target cluster at the time the changefeeds are created:

  * If the flag is enabled, changefeeds carry schema changes: columns [added to or dropped from](../yql/reference/syntax/alter_table/columns.md) a source table are added to or dropped from its replica. Changing column default values or `NOT NULL` constraints in the source tables is refused, because the changefeed cannot pass these changes to the replica.
  * If the flag is disabled, you cannot add or delete columns in the source tables, because the replica would not receive the change.

* Replicated source tables and their secondary indexes cannot be renamed, because a table with a changefeed cannot be moved.
* During asynchronous replication, replicas are available only for reading.

## Error Handling During Asynchronous Replication {#error-handling}

Possible errors during asynchronous replication can be grouped into the following classes:

* **Temporary failures**, such as transport errors, system overload, etc. Requests will be resent until they are processed successfully.
* **Critical errors**, such as access violation errors, schema errors, etc. Replication will be aborted, and the [description](../reference/ydb-cli/commands/scheme-describe.md) of the asynchronous replication instance will include the text of the error.

{% note warning %}

After fixing the cause of a critical error, you can resume asynchronous replication without dropping the instance. First pause it, then set its state to `STANDBY`:

```yql
ALTER ASYNC REPLICATION my_replication SET (STATE = 'PAUSED');
ALTER ASYNC REPLICATION my_replication SET (STATE = 'STANDBY');
```

Make sure the pause and processing of accumulated changes fit within the [record retention period](cdc.md#retention-period). For details, see [ALTER ASYNC REPLICATION](../yql/reference/syntax/alter-async-replication.md).

{% endnote %}

For more information about error classes and how to address them, refer to [Error Handling](../reference/ydb-sdk/error_handling.md).

## Consistency Levels of Replicated Data {#consistency-levels}

### Row-Level Data Consistency {#consistency-level-row}

The Change Data Capture used for asynchronous replication [guarantees](cdc.md#guarantees) that changes to the same [primary key](datamodel/table.md) are delivered in the exact order in which they occurred at the source. This ensures row-level data consistency.

Data written to replica objects in this mode becomes available for reading immediately.

### Global Data Consistency {#consistency-level-global}

When [transactions](transactions.md) are performed at the source, several rows in a table or even rows in different table partitions may be atomically modified. Global data consistency at the target implies preserving atomicity: changes "appear" (become available for reading) in a consistent manner.

To ensure global data consistency, changefeeds must be created with [barriers](cdc.md#barriers) enabled. Data is buffered directly in the partitions of replica objects between barriers. When the next set of barriers from all topics is received, the changes are committed and become available for reading. As a result, the data at the target is consistent as of the timestamp specified in the barrier. If we assume that barriers are created every 10 seconds at the source (the default value), then under normal conditions the target also commits and publishes the set of changes from the source every 10 seconds.

#### Change Commit Interval {#commit-interval}

By default changes are committed no more than once every 10 seconds. You can override the change commit interval by specifying the [COMMIT_INTERVAL](../yql/reference/syntax/create-async-replication.md#params) option when creating an asynchronous replication instance.

{% note info %}

The change commit interval directly affects the barrier emission interval in the changefeed — the parameter values are synchronized. Thus, changes are usually committed at the same frequency as barriers appear in the changefeeds. However, in some cases, for example, if there is an uneven load across tables, barriers in changefeeds may appear at significantly different times, which can increase the change commit interval. You can find information about the lag in the [description](../reference/ydb-cli/commands/scheme-describe.md) of the asynchronous replication instance.

{% endnote %}

## Asynchronous Replication Completion {#done}

Completion of asynchronous replication might be an end goal of data migration from one database to another. In this case the client stops writing data to the source, waits for the zero replication lag, and completes replication. After the replication process is completed, replicas become available both for reading and writing. Then you can switch the load from the source database to the target database and complete data migration.

Before completing replication, get an up-to-date lag value using `scheme describe --stats`. If the value is unavailable, wait for reporting to resume: a missing value or a previously displayed zero does not confirm that all changes have been transferred.

{% note info %}

You cannot resume completed asynchronous replication.

{% endnote %}

{% note warning %}

{{ ydb-short-name }} currently supports only **forced** completion of asynchronous replication, when no additional checks are performed for data consistency, replication lag, etc.

{% endnote %}

To complete asynchronous replication, use the [ALTER ASYNC REPLICATION](../yql/reference/syntax/alter-async-replication.md) YQL expression.

## Dropping an Asynchronous Replication Instance {#drop}

When you drop an asynchronous replication instance:

* Changefeeds are deleted in the source tables.
* The source tables are unlocked: the [restrictions](#restrictions) on renaming them and changing their columns no longer apply.
* Optionally, all replicas are deleted.
* Asynchronous replication instance is deleted.

{% note warning %}

If asynchronous replication is dropped without prior [completion](#done) and replica objects are not deleted, they will remain available only for reading. Do not use dropping as a substitute for completing replication. `DROP ASYNC REPLICATION ... CASCADE` also deletes the replica objects.

{% endnote %}

To drop an asynchronous replication instance, use the [DROP ASYNC REPLICATION](../yql/reference/syntax/drop-async-replication.md) YQL expression.
