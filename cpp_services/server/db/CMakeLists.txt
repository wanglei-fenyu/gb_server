# ============================================================
# db_server
# ============================================================
# 账号与玩家路由的业务核心，HTTP 与 NATS 两套入口共用纯逻辑模块：
#   auth_logic / auth_service  注册（雪花分配 player_id）、登录、会话、玩家数据（PostgreSQL + Redis）
#   pg_catalog / pg_cluster   SQL 目录契约与多 database 集群（预创建库 + schema + migration）
#   player_picker           首次登录选址（一致性 hash 组环 + 组内负载/权重，纯逻辑）
#   route_store                玩家路由花名册（Redis <cluster>:player_route:<id>，下线按 epoch 条件删除）
#   scene_store                片归属表 <cluster>:slices（Lua 首次登记无 PUBLISH）+ 玩家场景位置 <cluster>:player_scene:<id>
#   db_nats_handlers           db.req 薄适配层（13 个消息编号，队列组 db-svc）
#   DbWorkerLogic             逻辑 Worker（OnStartup 注册订阅）
#
# 对外契约：
#   HTTP  POST /api/register, /api/login, /api/session/verify, /api/logout
#   NATS  db.req / auth.* / player.* / route.* / slice.resolve / scene.presence.*（客户端层统一前置 <cluster>.）
#
# Go login 服务通过 NATS 调用上述 subject；gateway 首包通过 route.get
# 校验玩家落点，game 登录后通过 route.set 写花名册。
# 依赖：PostgreSQL（pg middleware）、Redis（redis middleware）
#
# S1：拆出 core（纯逻辑，供 gb_tests 链接）与 app（运行时装配）两个库 target，
#     可执行文件只保留 main.cpp；文件位置与 include 路径均未变化。
# S8：core/app 各归一个模块（gb.server.db.core / gb.server.db.app），
#     实现单元改 module 模式，服务头已合并进接口单元并删除。
# S9：移除服务目录 include 路径（模块接口单元已不再依赖本地头）。
# S10：由 gb_add_server(db) 统一创建 core / app / exe 并自动收拢模块源文件。
# S11：目录收敛到 server/db/（CMakeLists.txt 与 main.cpp 在服务根），
#      core/app 内的分片各占一个以分片名命名的子目录。
# ============================================================

cmake_policy(SET CMP0144 NEW)

gb_add_server(db)
