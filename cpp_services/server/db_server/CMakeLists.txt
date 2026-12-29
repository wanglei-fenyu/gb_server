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
# ============================================================

set(TARGET_NAME db_server)

cmake_policy(SET CMP0144 NEW)

add_executable(${TARGET_NAME})

if(MSVC)
    target_compile_options(${TARGET_NAME} PRIVATE /bigobj)
endif()

# ========== 收集公共源码（cpp_services/common 目录）==========
if(NOT COMMON_CPP_DIR)
    set(COMMON_CPP_DIR ${CMAKE_SOURCE_DIR}/cpp_services/common)
endif()
set(ALL_FILE ${COMMON_CPP_DIR})
collectHeadFiles(ALL_INC ALL_FILE)
collectSrcFiles(ALL_SRC ALL_FILE)
collectAllSrcFiles(ALL_INC_SRC ALL_FILE)

# ========== 收集 protobuf 生成代码 ==========
set(PROTOBUF_DIR ${CMAKE_SOURCE_DIR}/cpp_services/protobuf)
set(PROT_FILE ${PROTOBUF_DIR})
collectHeadFiles(PROT_INC PROT_FILE)
collectSrcFiles(PROT_SRC PROT_FILE)
collectAllSrcFiles(PROT_INC_SRC PROT_FILE)

# ========== 收集当前子工程源码 ==========
if(NOT MAIN_CPP_DIR)
    set(MAIN_CPP_DIR ${CMAKE_CURRENT_LIST_DIR})
endif()
set(ALL_MY_FILE_MAIN ${MAIN_CPP_DIR})

collectHeadFiles(MY_INC_MAIN ALL_MY_FILE_MAIN)
collectSrcFiles(MY_INC_SRC_MAIN ALL_MY_FILE_MAIN)
collectAllSrcFiles(MY_INC_SRC_MAIN ALL_MY_FILE_MAIN)

# ========== 添加源文件 ==========
target_sources(${TARGET_NAME} PRIVATE
    ${ALL_INC_SRC}
    ${PROT_INC_SRC}
    ${MY_INC_SRC_MAIN}
)

# ========== 包含目录 ==========
target_include_directories(${TARGET_NAME} PRIVATE
    ${CMAKE_SOURCE_DIR}/cpp_services/common
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_CURRENT_LIST_DIR}
)

conan_link_libraries(${TARGET_NAME} PRIVATE)
