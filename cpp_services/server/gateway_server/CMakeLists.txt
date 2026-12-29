# ============================================================
# gateway_server
# ============================================================
# S1：拆出 core（纯逻辑，供 gb_tests 链接）与 app（运行时装配）两个库 target，
#     可执行文件只保留 main.cpp；文件位置与 include 路径均未变化。
# S8：core/app 各归一个模块（gb.server.gateway.core / gb.server.gateway.app），
#     实现单元改 module 模式，服务头已合并进接口单元并删除。
#     game_link_table（纯逻辑）归 core；game_discovery 因持有 GameLinkManager
#     由 core 迁入 app，避免 core<->app 模块环。
# ============================================================

set(TARGET_NAME gateway_server)
set(CORE_TARGET gb_server_gateway_core)
set(APP_TARGET  gb_server_gateway_app)

cmake_policy(SET CMP0144 NEW)

# ========== 纯逻辑 core 库 ==========
gb_add_library(${CORE_TARGET}
    gateway_route.cpp
    gateway_state.cpp
    CXX_MODULES
    gateway_core.cppm
)
target_include_directories(${CORE_TARGET} PUBLIC ${CMAKE_CURRENT_LIST_DIR})
target_link_libraries(${CORE_TARGET} PUBLIC gb_assembly gb_proto)

# ========== 运行时 app 库 ==========
gb_add_library(${APP_TARGET}
    GatewayApp.cpp
    GatewayWorkerLogic.cpp
    game_discovery.cpp
    game_link_manager.cpp
    gateway_handlers.cpp
    CXX_MODULES
    gateway_app.cppm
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
