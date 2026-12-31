RECURSE_FOR_TESTS(
)

YQL_LIBRARY()

SRCS(
    build_index__cancel.cpp
    build_index.cpp
    build_index__create.cpp
    build_index__forget.cpp
    build_index__get.cpp
    build_index.h
    build_index_helpers.cpp
    build_index_helpers.h
    build_index__list.cpp
    build_index__progress.cpp
    build_index_tx_base.cpp
    build_index_tx_base.h
    common.h
    common.cpp
    index_build_info.cpp
    index_build_info.h
    index_utils.cpp
    index_utils.h
    operation_prepare_vector_index.cpp
)

GENERATE_ENUM_SERIALIZATION(index_build_info.h)

PEERDIR(
    contrib/libs/protobuf
    library/cpp/deprecated/enum_codegen
    ydb/core/base
    ydb/core/protos
    ydb/core/scheme
    ydb/core/statistics
    ydb/core/tablet_flat
    ydb/core/tx
    ydb/core/tx/datashard
)

END()
