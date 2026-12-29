# ============================================================================
# tests/CMakeLists.txt — gb_tests 统一测试与基准可执行文件
#
# 目录结构：
#   common/      公共测试辅助（main、回环服务器、客户端、断言/等待工具）
#   unit/        单元测试（tag: [unit]），按 common 模块分子目录：
#     app/ buffer/ config/ ctrl/ log/ middleware/ misc/ msgpack/
#     observability/ security/ server/ timer/ worker/
#     network/http/ network/io/ network/router/ network/rpc/
#   microbench/  微基准    （tag: [microbench]）
#   macrobench/  宏基准    （tag: [macrobench]）
#   lua/         Lua 绑定测试（Catch2 入口 + 自研 Lua 框架）
#     unit/        Lua 单元测试（tag: [lua-unit]，不依赖外部服务）
#     integration/ Lua 集成测试（tag: [lua-integration]，依赖 Redis/PG/NATS/ETCD）
#
# 运行：
#   gb_tests [unit]
#   gb_tests [microbench]
#   gb_tests [macrobench]
#   gb_tests [lua-unit]
#   gb_tests [lua-integration]
#   gb_tests            （全部）
# ============================================================================

set(TARGET_NAME gb_tests)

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

# ========== 收集当前测试目录全部源文件（含子目录）==========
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
    # 服务专属纯逻辑模块：单测直接链接（不含网络/HTTP 依赖）
    ${CMAKE_SOURCE_DIR}/cpp_services/server/db_server/auth_logic.cpp
    ${CMAKE_SOURCE_DIR}/cpp_services/server/db_server/pg_catalog.cpp
    ${CMAKE_SOURCE_DIR}/cpp_services/server/db_server/player_picker.cpp
    ${CMAKE_SOURCE_DIR}/cpp_services/server/db_server/gateway_directory.cpp
    ${CMAKE_SOURCE_DIR}/cpp_services/server/db_server/group_ring.cpp
    ${CMAKE_SOURCE_DIR}/cpp_services/server/db_server/route_store.cpp
    ${CMAKE_SOURCE_DIR}/cpp_services/server/db_server/scene_store.cpp
    ${CMAKE_SOURCE_DIR}/cpp_services/server/game_server/game_state.cpp
    ${CMAKE_SOURCE_DIR}/cpp_services/server/game_server/game_protocol.cpp
    ${CMAKE_SOURCE_DIR}/cpp_services/server/game_server/game_login_service.cpp
    ${CMAKE_SOURCE_DIR}/cpp_services/server/game_server/game_player_data.cpp
    ${CMAKE_SOURCE_DIR}/cpp_services/server/gateway_server/gateway_state.cpp
    ${CMAKE_SOURCE_DIR}/cpp_services/server/gateway_server/gateway_route.cpp
    ${CMAKE_SOURCE_DIR}/cpp_services/server/scene_server/scene_shard.cpp
    ${CMAKE_SOURCE_DIR}/cpp_services/server/scene_server/slice_worker_table.cpp
)

# ========== 包含目录 ==========
target_include_directories(${TARGET_NAME} PRIVATE
    ${CMAKE_SOURCE_DIR}/cpp_services/common
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_CURRENT_LIST_DIR}
    ${CMAKE_SOURCE_DIR}/cpp_services/server/db_server
    ${CMAKE_SOURCE_DIR}/cpp_services/server/game_server
    ${CMAKE_SOURCE_DIR}/cpp_services/server/gateway_server
    ${CMAKE_SOURCE_DIR}/cpp_services/server/scene_server
)

conan_link_libraries(${TARGET_NAME} PRIVATE)

# ========== Catch2 链接 ==========
target_link_libraries(${TARGET_NAME} PRIVATE Catch2::Catch2)
