log.Info("load script ...")

local function test_msg_pack()
    local bin = msgpack.pack(19, "aaa", 100)
    local a, b, c = msgpack.unpack(bin)
    log.Info(""..a)
    log.Info(""..b)
    log.Info(""..c)
end
test_msg_pack()

local function test_timer()
    -- Test 1: one-shot steady timer
    local oneshot_fired = false
    timer.Register(100, function()
        oneshot_fired = true
        log.Info("[TimerTest] one-shot fired")
    end, false)

    -- Test 2: looping timer + cancel after 3 ticks
    local loop_count = 0
    timer.Register(50, function(timer_id)
        loop_count = loop_count + 1
        log.Info("[TimerTest] loop tick " .. loop_count)
        if loop_count >= 3 then
            timer.UnRegister(timer_id)
            log.Info("[TimerTest] loop cancelled")
        end
    end, true)

    -- Test 3: system timer
    timer.RegisterSystem(120, function()
        log.Info("[TimerTest] system timer fired")
    end, false)

    -- Test 4: cancel before fire
    local cancel_id = timer.Register(5000, function()
        log.Error("[TimerTest] FAIL: cancelled timer fired!")
    end, false)
    timer.UnRegister(cancel_id)
    log.Info("[TimerTest] cancel_id=" .. tostring(cancel_id))

    -- Check results after timers should have fired
    timer.Register(400, function()
        if oneshot_fired then
            log.Info("[TimerTest] RESULT: one-shot PASS")
        else
            log.Error("[TimerTest] RESULT: one-shot FAIL")
        end
        if loop_count >= 3 then
            log.Info("[TimerTest] RESULT: loop PASS")
        else
            log.Error("[TimerTest] RESULT: loop FAIL (count=" .. loop_count .. ")")
        end
        if cancel_id ~= nil then
            log.Info("[TimerTest] RESULT: cancel PASS")
        else
            log.Error("[TimerTest] RESULT: cancel FAIL - id is nil")
        end
        log.Info("[TimerTest] all done")
    end, false)
end

timer.Register(200, function()
    log.Info("===== TimerTest BEGIN =====")
    test_timer()
end, false)


function world()
    log.Error("xxxxxxxxx")
end



function lua_rpc_test(reply)
    log.Warning("lua_rpc_test")
end

function lua_rpc_test_args(reply,a)
    log.Warning("lua_rpc_test_args"..":"..a)
    reply:Invoke(a..a)        
end

net.Register("lua_rpc_test",lua_rpc_test)
net.Register("lua_rpc_test_args",lua_rpc_test_args)



function hello(session,message)
    log.Error("xxxxxxxxxxxxxxxxxxxxxx")
    log.Error(message:msg())
    log.Info("msg:"..message:msg().." index:"..message:index())
    log.Warning(message:index().."")
    --net.Send(session,1,2,"TestMsg",message)
end
net.Listen(1,hello,"TestMsg")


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
