# ============================================================
# gateway_server
# ============================================================
# S1：拆出 core（纯逻辑，供 gb_tests 链接）与 app（运行时装配）两个库 target，
#     可执行文件只保留 main.cpp；文件位置与 include 路径均未变化。
# S8：core/app 各归一个模块（gb.server.gateway.core / gb.server.gateway.app），
#     实现单元改 module 模式，服务头已合并进接口单元并删除。
# S9：移除服务目录 include 路径（模块接口单元已不再依赖本地头）。
#     game_link_table（纯逻辑）归 core；game_discovery 因持有 GameLinkManager
#     由 core 迁入 app，避免 core<->app 模块环。
# S10：由 gb_add_server(gateway) 统一创建 core / app / exe 并自动收拢模块源文件。
# S11：目录收敛到 server/gateway/（CMakeLists.txt 与 main.cpp 在服务根），
#      core/app 内的分片各占一个以分片名命名的子目录。
# ============================================================

cmake_policy(SET CMP0144 NEW)

gb_add_server(gateway)
