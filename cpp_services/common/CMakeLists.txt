# ============================================================================
# cpp_services/common — 公共能力库（S4-S7：base/net/script/中间件/runtime/assembly 均已模块化）
#
# 分层（依赖只能向下，具体以 target_link_libraries 声明为准）：
#   gb_base       稳定基础能力（不依赖任何第一方 target）
#   gb_contracts  契约/协议层（独立目录 cpp_services/contracts）
#   gb_net        消息流 / io / http 基础 / 共享 IO 池（不认识 Script / Worker）
#   gb_script     Lua 执行与沙箱
#   gb_mw_*       五个中间件，各自独立 target
#   gb_runtime    Worker / 路由 / RPC / 网络管理 / 应用生命周期（含 admin）
#   gb_assembly   注册胶水 / Lua 绑定 / proto 适配 / 中间件装配（最上层）
#
# S3 落点：
#   - 契约文件已迁到 cpp_services/contracts（gb_contracts）。
#   - io_service_pool.* 与 process_io_context.* 归 gb_net：gb_net 不再依赖 gb_runtime，
#     net ↔ runtime 静态库环消除。
#   - server_app.cpp 归 gb_runtime；中间件生命周期经 app/server_assembly.h 注入，
#     默认实现 server_assembly_default.cpp 在 gb_assembly。
#   - observability/admin_{server,config} 归 gb_runtime（只依赖 base/net/runtime）。
#   - S6 已把中间件中对 Worker/Executor 的依赖（nats 分片/定时器、etcd 回调投递）
#     改为 gb_assembly 启动时注入的运行时钩子，gb_mw_nats/gb_mw_etcd 不再依赖 gb_runtime。
# ============================================================================

# ---------------------------------------------------------------- gb_base
# S4：gb_base 已全部模块化（12 个模块，接口单元 .cppm + 实现单元 .cpp）。
# 原头文件已删除；target 内不再 include 任何第一方头。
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
    misc/env_file.cpp
    misc/res_path.cpp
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
    CXX_MODULES
    buffer/buffer.cppm
    ctrl/ctrl.cppm
    define/define.cppm
    define/proto_fwd.cppm
    log/log.cppm
    log/net_log_help.cppm
    misc/config.cppm
    misc/misc.cppm
    msgpack/msgpack.cppm
    observability/metrics.cppm
    observability/trace.cppm
    security/security.cppm
    timer/timer.cppm
)

# ---------------------------------------------------------------- gb_net
gb_add_library(gb_net
    misc/endpoint_help.cpp
    network/io/client.cpp
    network/io/io_service_pool.cpp
    network/io/kcp_listener.cpp
    network/io/listener.cpp
    network/io/process_io_context.cpp
    network/io/server.cpp
    network/io/session.cpp
    network/io/timer_worker.cpp
    network/message_stream/byte_stream.cpp
    network/message_stream/flow_controller.cpp
    network/message_stream/message_stream.cpp
    network/message_stream/transport/kcp_transport.cpp
    network/message_stream/transport/ssl_transport.cpp
    network/message_stream/transport/tcp_transport.cpp
    CXX_MODULES
    network/base.cppm
    network/http/http.cppm
    network/io/io.cppm
    network/message_stream/stream.cppm
)

# ---------------------------------------------------------------- gb_script
gb_add_library(gb_script
    script/lua_log_source.cpp
    script/lua_pb_parse.cpp
    script/lua_sandbox.cpp
    script/script.cpp
    CXX_MODULES
    script/script.cppm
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
    CXX_MODULES
    middleware/redis/redis.cppm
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
    CXX_MODULES
    middleware/postgres/postgres.cppm
)

gb_add_library(gb_mw_nats
    middleware/nats/nats_manager.cpp
    middleware/nats/nats_manager_callbacks.cpp
    middleware/nats/nats_manager_publish.cpp
    middleware/nats/nats_manager_request.cpp
    middleware/nats/nats_manager_shard.cpp
    middleware/nats/nats_manager_subscribe.cpp
    middleware/nats/nats_shard_dispatch.cpp
    CXX_MODULES
    middleware/nats/nats.cppm
)

gb_add_library(gb_mw_etcd
    middleware/etcd/etcd_manager.cpp
    middleware/etcd/etcd_manager_coro.cpp
    middleware/etcd/etcd_manager_kv.cpp
    middleware/etcd/etcd_manager_lease.cpp
    middleware/etcd/etcd_manager_watch.cpp
    middleware/etcd/service_directory.cpp
    middleware/etcd/service_registry.cpp
    CXX_MODULES
    middleware/etcd/etcd.cppm
)

gb_add_library(gb_mw_mongodb
    middleware/mongodb/mongo_config.cpp
    middleware/mongodb/mongo_config_loader.cpp
    middleware/mongodb/mongo_manager.cpp
    CXX_MODULES
    middleware/mongodb/mongodb.cppm
)

# ---------------------------------------------------------------- gb_runtime
# S7：runtime 拆为 6 个模块（contracts 独立模块在 gb_contracts）。
# register_script 归 gb_assembly（gb.assembly.script），runtime 通过注入的 Lua 绑定注册表调用。
gb_add_library(gb_runtime
    app/app.cpp
    app/server_app.cpp
    network/http/register_http.cpp
    network/manager/network_manager.cpp
    network/router/router.cpp
    network/rpc/register_rpc.cpp
    network/rpc/rpc_call.cpp
    network/rpc/rpc_function_help.cpp
    network/rpc/rpc_reply.cpp
    network/rpc/rpc_timer_pool.cpp
    observability/admin_config.cpp
    observability/admin_server.cpp
    script/lua_reload.cpp
    worker/worker.cpp
    worker/worker_manager.cpp
    CXX_MODULES
    app/runtime_app.cppm
    network/manager/network.cppm
    network/router/router.cppm
    network/http/runtime_http.cppm
    observability/admin.cppm
    worker/worker.cppm
)

# ---------------------------------------------------------------- gb_assembly
# S7：装配胶水（middleware register_* / lua_bson）与脚本注册统一归 assembly 模块。
gb_add_library(gb_assembly
    app/server_assembly_default.cpp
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
    script/register_proto_msg.cpp
    script/register_script.cpp
    timer/register_timer.cpp
    CXX_MODULES
    assembly/assembly.cppm
    assembly/assembly_middleware.cppm
    assembly/assembly_script.cppm
)

# ============================================================================
# 第一方 target 依赖（全部在 target 定义之后声明）
# ============================================================================

target_link_libraries(gb_net PUBLIC gb_base)
target_link_libraries(gb_script PUBLIC gb_base)

target_link_libraries(gb_mw_redis PUBLIC gb_base gb_net)
target_link_libraries(gb_mw_postgres PUBLIC gb_base gb_net)
# S6 起 nats 分片调度 / etcd 回调投递改用 assembly 注入的运行时钩子，中间件不再依赖 gb_runtime
target_link_libraries(gb_mw_nats PUBLIC gb_base gb_net)
target_link_libraries(gb_mw_etcd PUBLIC gb_base gb_net)
target_link_libraries(gb_mw_mongodb PUBLIC gb_base gb_net)

target_link_libraries(gb_runtime PUBLIC
    gb_base
    gb_net
    gb_script
    gb_contracts
)

target_link_libraries(gb_assembly PUBLIC
    gb_base
    gb_net
    gb_script
    gb_runtime
    gb_contracts
    gb_mw_redis
    gb_mw_postgres
    gb_mw_nats
    gb_mw_etcd
    gb_mw_mongodb
    gb_proto
)
