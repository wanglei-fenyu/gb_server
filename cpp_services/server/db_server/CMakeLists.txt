# ============================================================
# db_server
# ============================================================
# 账号与玩家路由的业务核心，HTTP 与 NATS 两套入口共用纯逻辑模块：
#   auth_logic / auth_service  注册（雪花分配 player_id）、登录、会话、玩家数据（PostgreSQL + Redis）
#   pg_catalog / pg_cluster   SQL 目录契约与多 database 集群（预创建库 + schema + migration）
#   player_picker           首次登录选址（一致性 hash 组环 + 组内负载/权重，纯逻辑）
#   route_store                玩家路由花名册（Redis player_route:<id>，下线按 epoch 条件删除）
#   scene_store                片归属表 gb:slices（Lua 首次登记无 PUBLISH）+ 玩家场景位置 player_scene:<id>
#   db_nats_handlers           gb.db.req 薄适配层（11 个消息编号，队列组 db-svc）
#   DbWorkerLogic             逻辑 Worker（OnStartup 注册订阅）
#
# 对外契约：
#   HTTP  POST /api/register, /api/login, /api/session/verify, /api/logout
#   NATS  gb.db.req / gb.auth.* / gb.player.* / gb.route.* / slice.resolve / scene.presence.*
#
# Go login 服务通过 NATS 调用上述 subject；gateway 首包通过 route.get
# 校验玩家落点，game 登录后通过 route.set 写花名册。
# 依赖：PostgreSQL（pg middleware）、Redis（redis middleware）
#
# S1：拆出 core（纯逻辑，供 gb_tests 链接）与 app（运行时装配）两个库 target，
#     可执行文件只保留 main.cpp；文件位置与 include 路径均未变化。
# S8：core/app 各归一个模块（gb.server.db.core / gb.server.db.app），
#     实现单元改 module 模式，服务头已合并进接口单元并删除。
# ============================================================

set(TARGET_NAME db_server)
set(CORE_TARGET gb_server_db_core)
set(APP_TARGET  gb_server_db_app)

cmake_policy(SET CMP0144 NEW)

# ========== 纯逻辑 core 库 ==========
gb_add_library(${CORE_TARGET}
    auth_logic.cpp
    auth_service.cpp
    gateway_directory.cpp
    group_ring.cpp
    pg_catalog.cpp
    pg_cluster.cpp
    player_picker.cpp
    route_store.cpp
    scene_store.cpp
    CXX_MODULES
    db_core.cppm
)
target_include_directories(${CORE_TARGET} PUBLIC ${CMAKE_CURRENT_LIST_DIR})
target_link_libraries(${CORE_TARGET} PUBLIC gb_assembly gb_proto)

# ========== 运行时 app 库 ==========
gb_add_library(${APP_TARGET}
    DbServer.cpp
    DbWorkerLogic.cpp
    db_nats_handlers.cpp
    CXX_MODULES
    db_app.cppm
)
target_include_directories(${APP_TARGET} PUBLIC ${CMAKE_CURRENT_LIST_DIR})
target_link_libraries(${APP_TARGET} PUBLIC ${CORE_TARGET})

# ========== 可执行文件 ==========
add_executable(${TARGET_NAME} main.cpp)

if(MSVC)
    target_compile_options(${TARGET_NAME} PRIVATE /bigobj)
endif()

target_link_libraries(${TARGET_NAME} PRIVATE ${APP_TARGET})
conan_link_libraries(${TARGET_NAME} PRIVATE)
