# ============================================================================
# cpp_services/common — 公共能力库（S10：源文件由模块声明自动归属）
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
