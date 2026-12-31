YQL_LIBRARY()

SRCS(
    checks.h
    local_index_helpers.h
)

PEERDIR(
    ydb/core/mind/hive
    ydb/services/bg_tasks
    ydb/core/tx/schemeshard/olap/operations/alter
)

END()
