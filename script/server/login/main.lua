-- login 服务入口
log.Info("load script ... login")

-- 通用引导（msgpack / timer 自测、RPC、监听示例）
require("common.bootstrap")

-- ── HTTP Lua 路由（login_server 启用 HttpLuaBridge）────────────────────────
-- 线程模型：IO 线程收到请求 → Router::GetExecutor(MT_Http, uid) 路由
--   uid==0（未配置 uid 提取）→ main_worker 帧循环执行本 Lua 回调
--   Policy::Stateful → 实体绑定路由 / Policy::Stateless → hash(uid) 路由
if http then
    -- 同步 handler
    http.Get("/lua/ping", function(res, req)
        log.Info("[HttpLua] GET /lua/ping, path=" .. req:path())
        res:write(200, "lua-pong " .. req:path())
        res:send()
    end)

    -- POST body 回显
    -- 注意：req:content() 读取后流缓冲区被消耗（一次读取，勿重复调用）
    http.Post("/lua/echo", function(res, req)
        local body = req:content()
        log.Info("[HttpLua] POST /lua/echo, content=" .. body)
        res:write(200, "echo:" .. body)
        res:send()
    end)

    -- 异步 handler：set_async 后返回不自动发送，慢操作完成（模拟查库）手动 send
    http.Get("/lua/async", function(res, req)
        res:set_async()
        timer.Register(100, function()
            res:write(200, "lua-async-done")
            res:send()
        end, false)
    end)

    -- 路由键提取：?uid=10001 → Router 路由（login 默认 Stateless → hash 到业务 worker）
    http.Get("/lua/uid", function(res, req)
        log.Info("[HttpLua] GET /lua/uid, query=" .. req:query_string())
        res:write(200, "uid-route")
        res:send()
    end, { uid = "query:uid" })
end
