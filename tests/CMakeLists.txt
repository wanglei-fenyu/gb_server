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
#
# S1：不再自行全量编译 common/protobuf 与服务纯逻辑源码，改为链接公共库 target。
# S8：测试改为 import 服务 core 模块（gb.server.<svc>.core）。
# S9：测试辅助头合并为 gb.test.common / gb.test.lua 模块并删除，取消全部 include 路径。
# S10：测试源码与测试模块改为 GLOB_RECURSE + CONFIGURE_DEPENDS 自动收集。
# ============================================================================

set(TARGET_NAME gb_tests)

cmake_policy(SET CMP0144 NEW)

add_executable(${TARGET_NAME})

if(MSVC)
    target_compile_options(${TARGET_NAME} PRIVATE /bigobj)
endif()

# ========== 自动收集当前测试目录全部源文件（含子目录）==========
# 新增 .cpp / .cppm 无需修改本文件；CONFIGURE_DEPENDS 会在文件增删时触发重配。
file(GLOB_RECURSE TEST_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_LIST_DIR}/*.cpp")
file(GLOB_RECURSE TEST_MODULES CONFIGURE_DEPENDS "${CMAKE_CURRENT_LIST_DIR}/*.cppm")

target_sources(${TARGET_NAME} PRIVATE ${TEST_SOURCES})
target_sources(${TARGET_NAME} PRIVATE
    FILE_SET CXX_MODULES
    BASE_DIRS ${CMAKE_CURRENT_LIST_DIR}
    FILES ${TEST_MODULES}
)

conan_link_libraries(${TARGET_NAME} PRIVATE)

# ========== 公共库 / 服务纯逻辑库 / Catch2 链接 ==========
target_link_libraries(${TARGET_NAME} PRIVATE
    gb_assembly
    gb_proto
    gb_server_db_core
    gb_server_game_core
    gb_server_gateway_core
    gb_server_scene_core
    Catch2::Catch2
)
