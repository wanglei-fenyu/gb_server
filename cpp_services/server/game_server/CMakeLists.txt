# ============================================================
# game_server
# ============================================================
# S1：拆出 core（纯逻辑，供 gb_tests 链接）与 app（运行时装配）两个库 target，
#     可执行文件只保留 main.cpp；文件位置与 include 路径均未变化。
# ============================================================

set(TARGET_NAME game_server)
set(CORE_TARGET gb_server_game_core)
set(APP_TARGET  gb_server_game_app)

cmake_policy(SET CMP0144 NEW)

# ========== 纯逻辑 core 库 ==========
gb_add_library(${CORE_TARGET}
    game_login_service.cpp
    game_player_data.cpp
    game_protocol.cpp
    game_state.cpp
)
target_include_directories(${CORE_TARGET} PUBLIC ${CMAKE_CURRENT_LIST_DIR})
target_link_libraries(${CORE_TARGET} PUBLIC gb_assembly gb_proto)

# ========== 运行时 app 库 ==========
gb_add_library(${APP_TARGET}
    GameApp.cpp
    GameWorkerLogic.cpp
    game_nats_client.cpp
    game_nats_handlers.cpp
    game_tcp_handlers.cpp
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
