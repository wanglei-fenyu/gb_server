# ============================================================================
# cpp_services/common — 公共能力库（S1：仅建立库级链接边界，源码仍为 include 模式）
#
# 分层（依赖只能向下，具体以 target_link_libraries 声明为准）：
#   gb_base       稳定基础能力
#   gb_net        消息流 / io / http 基础
#   gb_script     Lua 执行与沙箱
#   gb_mw_*       五个中间件，各自独立 target
#   gb_runtime    Worker / 路由 / RPC / 网络管理 / 应用生命周期
#   gb_assembly   注册胶水 / Lua 绑定 / proto 适配 / admin（最上层）
#
# 说明（S1 临时归属，待 S3/S7 解耦后迁回计划表）：
#   - app/server_app.cpp 目前直接 include 并调用中间件与 NatsManager，
#     暂放在 gb_assembly，避免 gb_runtime 反向依赖中间件；S3 去装配后回归 runtime。
#   - io_service_pool.*、script/register_script.*、script/lua_reload.*、
#     misc/process_io_context.* 目前与 Worker/Script/io 互相引用，
#     暂放在 gb_runtime；S3/S7 解耦后再归位（register_script 目标是 assembly）。
#   - nats_shard_dispatch.* 依赖 Router/Worker，暂随 gb_mw_nats 放置，避免头文件反向引用。
#   - 仅建 target、不动源码：文件位置与 include 路径保持原样。
# ============================================================================

# ---------------------------------------------------------------- gb_base
gb_add_library(gb_base
    buffer/block_wrappers.cpp
    buffer/buffer.cpp
    buffer/compressed_stream.cpp
    buffer/gzip_stream.cpp
    buffer/lz4.cpp
    ctrl/shutdown.cpp
    ctrl/signal_handler.cpp
    log/log.cpp
    log/log_config.cpp
    misc/config_loader.cpp
    misc/config_value.cpp
    misc/endpoint_help.cpp
    misc/env_file.cpp
    misc/nats_subject.cpp
    misc/res_path.cpp
    misc/runtime_config.cpp
    misc/snowflake.cpp
    msgpack/msgpack.cpp
    observability/metric_help.cpp
    observability/metric_worker.cpp
    observability/metrics.cpp
    observability/metrics_facade.cpp
    observability/trace.cpp
    security/credentials.cpp
    security/crypto_util.cpp
    security/password_hasher.cpp
    security/rate_limiter.cpp
    security/token.cpp
    timer/timer.cpp
    timer/timer_manager.cpp
)

# ---------------------------------------------------------------- gb_net
gb_add_library(gb_net
    network/io/client.cpp
    network/io/kcp_listener.cpp
    network/io/listener.cpp
    network/io/server.cpp
    network/io/session.cpp
    network/io/timer_worker.cpp
    network/message_stream/byte_stream.cpp
    network/message_stream/flow_controller.cpp
    network/message_stream/message_stream.cpp
    network/message_stream/transport/kcp_transport.cpp
    network/message_stream/transport/ssl_transport.cpp
    network/message_stream/transport/tcp_transport.cpp
)

# ---------------------------------------------------------------- gb_script
gb_add_library(gb_script
    script/lua_log_source.cpp
    script/lua_pb_parse.cpp
    script/lua_sandbox.cpp
    script/script.cpp
)

# ---------------------------------------------------------------- middleware
gb_add_library(gb_mw_redis
    middleware/redis/redis_config_loader.cpp
    middleware/redis/redis_connection.cpp
    middleware/redis/redis_connection_commands.cpp
    middleware/redis/redis_connection_coro.cpp
    middleware/redis/redis_connection_reactor.cpp
    middleware/redis/redis_connection_sync.cpp
    middleware/redis/redis_pool.cpp
    middleware/redis/redis_value.cpp
    middleware/redis/slice_directory.cpp
)

gb_add_library(gb_mw_postgres
    middleware/postgres/db_config.cpp
    middleware/postgres/db_pool.cpp
    middleware/postgres/pg_connection.cpp
    middleware/postgres/pg_connection_async.cpp
    middleware/postgres/pg_connection_coro.cpp
    middleware/postgres/pg_connection_group.cpp
    middleware/postgres/pg_connection_pipeline.cpp
    middleware/postgres/pg_connection_result.cpp
    middleware/postgres/pg_connection_sync.cpp
)

gb_add_library(gb_mw_nats
    middleware/nats/nats_manager.cpp
    middleware/nats/nats_manager_callbacks.cpp
    middleware/nats/nats_manager_publish.cpp
    middleware/nats/nats_manager_request.cpp
    middleware/nats/nats_manager_shard.cpp
    middleware/nats/nats_manager_subscribe.cpp
    middleware/nats/nats_shard_dispatch.cpp
)

gb_add_library(gb_mw_etcd
    middleware/etcd/etcd_manager.cpp
    middleware/etcd/etcd_manager_coro.cpp
    middleware/etcd/etcd_manager_kv.cpp
    middleware/etcd/etcd_manager_lease.cpp
    middleware/etcd/etcd_manager_watch.cpp
    middleware/etcd/service_directory.cpp
    middleware/etcd/service_registry.cpp
)

gb_add_library(gb_mw_mongodb
    middleware/mongodb/mongo_config.cpp
    middleware/mongodb/mongo_config_loader.cpp
    middleware/mongodb/mongo_manager.cpp
)

# ---------------------------------------------------------------- gb_runtime
gb_add_library(gb_runtime
    app/app.cpp
    app/types.cpp
    misc/process_io_context.cpp
    network/http/register_http.cpp
    network/io/io_service_pool.cpp
    network/manager/network_manager.cpp
    network/router/message_catalog.cpp
    network/router/router.cpp
    network/rpc/register_rpc.cpp
    network/rpc/rpc_call.cpp
    network/rpc/rpc_function_help.cpp
    network/rpc/rpc_reply.cpp
    network/rpc/rpc_timer_pool.cpp
    script/lua_reload.cpp
    script/register_script.cpp
    worker/worker.cpp
    worker/worker_manager.cpp
)

# ---------------------------------------------------------------- gb_assembly
gb_add_library(gb_assembly
    app/server_app.cpp
    middleware/etcd/register_etcd.cpp
    middleware/mongodb/lua_bson.cpp
    middleware/mongodb/register_mongodb.cpp
    middleware/nats/register_nats.cpp
    middleware/postgres/register_postgresql.cpp
    middleware/redis/register_redis.cpp
    middleware/redis/register_redis_generic.cpp
    middleware/redis/register_redis_helpers.cpp
    middleware/redis/register_redis_kv.cpp
    middleware/redis/register_redis_zset.cpp
    observability/admin_config.cpp
    observability/admin_server.cpp
    script/register_proto_msg.cpp
    timer/register_timer.cpp
)

# ============================================================================
# 第一方 target 依赖（全部在 target 定义之后声明）
# ============================================================================

target_link_libraries(gb_net PUBLIC
    gb_base
    # io_service_pool.h 当前在 gb_runtime（见文件头说明），net 与 runtime 存在真实循环；
    # 两者均为 STATIC 库，CMake 对静态库环路会自动重复归档。S3 解耦后消除。
    gb_runtime
)
target_link_libraries(gb_script PUBLIC gb_base)

target_link_libraries(gb_mw_redis PUBLIC gb_base gb_runtime)
target_link_libraries(gb_mw_postgres PUBLIC gb_base)
target_link_libraries(gb_mw_nats PUBLIC gb_base gb_net gb_runtime)
target_link_libraries(gb_mw_etcd PUBLIC gb_base gb_runtime)
target_link_libraries(gb_mw_mongodb PUBLIC gb_base)

target_link_libraries(gb_runtime PUBLIC
    gb_base
    gb_net
    gb_script
)

target_link_libraries(gb_assembly PUBLIC
    gb_base
    gb_net
    gb_script
    gb_runtime
    gb_mw_redis
    gb_mw_postgres
    gb_mw_nats
    gb_mw_etcd
    gb_mw_mongodb
    gb_proto
)
