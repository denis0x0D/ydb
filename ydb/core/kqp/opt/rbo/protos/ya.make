PROTO_LIBRARY()

SRCS(
    kqp_rbo_snapshot.proto
)

PEERDIR(
    ydb/core/protos
)

EXCLUDE_TAGS(GO_PROTO)

END()
