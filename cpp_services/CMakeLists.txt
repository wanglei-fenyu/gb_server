# ============================================================================
# cpp_services — 分层目录与公共库 target（S10：源文件由模块声明自动归属）
#
# 物理目录即依赖层次（低层不得依赖高层；越层由 tools/check_layers.py 校验）：
#   base/        基础层   gb.base.*        → gb_base
#   contracts/   契约     gb.contracts     → gb_contracts
#   component/   中层组件（物理归拢 net/script/middleware；模块前缀不变）
#     net/               gb.net.*         → gb_net
#     script/            gb.script.*      → gb_script
#     middleware/        gb.middleware.*  → gb_mw_*（五个独立 target）
#   runtime/     中上层   gb.runtime.*     → gb_runtime（worker/router/rpc/network/http/admin/app/redis）
#   assembly/    高层     gb.assembly.*    → gb_assembly（注册胶水 / Lua 绑定 / 中间件装配）
#   server/      业务层   gb.server.<svc>  → 各服务
#   protobuf/    生成的 protobuf 代码（gb_proto）
#
# 每个 target 用 MODULE_PREFIX 声明拥有的模块前缀；.cppm / .cpp 按源码里的
# `export module X;` / `module X;` 自动归属，新增文件无需修改本文件。
# 历史落点见 docs/modules/MIGRATION_PLAN.md（S3/S6/S9）。
# ============================================================================

gb_add_library(gb_base      MODULE_PREFIX gb.base)
gb_add_library(gb_net       MODULE_PREFIX gb.net)
gb_add_library(gb_script    MODULE_PREFIX gb.script)

# 中间件五个 target（S6 起不再依赖 gb_runtime）
gb_add_library(gb_mw_redis    MODULE_PREFIX gb.middleware.redis)
gb_add_library(gb_mw_postgres MODULE_PREFIX gb.middleware.postgres)
gb_add_library(gb_mw_nats     MODULE_PREFIX gb.middleware.nats)
gb_add_library(gb_mw_etcd     MODULE_PREFIX gb.middleware.etcd)
gb_add_library(gb_mw_mongodb  MODULE_PREFIX gb.middleware.mongodb)

gb_add_library(gb_runtime   MODULE_PREFIX gb.runtime)
gb_add_library(gb_assembly  MODULE_PREFIX gb.assembly)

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
    gb_mw_redis  # L3 runtime 向下使用 L2 中间件：runtime/redis 的进程级 RedisRuntime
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
