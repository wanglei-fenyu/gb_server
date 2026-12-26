-- 主线程（Main Worker，worker=0）通用入口：所有 C++ 服务共用
--
-- 主线程只承担全局/控制面逻辑：系统消息（user_unique_id == 0）、默认 HTTP 路由、
-- 跨 Worker 协调等；按玩家分片的业务逻辑仍在 server/<service>/main.lua（Normal Worker）。
--
-- 入口可通过 config.yml 的 lua.main_entry 外部指定（相对 script/ 的路径，如
-- server/game/main.lua），留空回到本文件；改配置后整类服务重启生效，
-- 已加载 Lua 内存态的热重载仍按各自 Worker 类型重新加载对应入口。
log.Info("load script ... common main worker")

-- 各服务的全局模块可按约定在本入口里 require（例如 common.<service>_global）。
-- 示例：留空，按需再补。
