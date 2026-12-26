-- ============================================================================
-- tests/lua/integration/nats_test.lua
--
-- NATS Lua 绑定集成测试（依赖外部 NATS，由 .env / GB_TEST_* 提供:4222）。
-- 覆盖：Connect/IsConnected、原始字节 Pub/Sub（Meta 往返）、
--       Subscribe/Reply + AsyncRequest、msgpack 模式、请求超时错误、
--       Await 协程风格。
-- ============================================================================

local T   = luatest
local env = dofile(_gb_lua_root .. "/lib/env.lua")

local function ensure_nats()
    if nats.IsConnected() then
        return
    end
    local ret = nats.Connect(env.nats_url)
    T.assert_eq(ret, 0, "nats.Connect failed: " .. env.nats_url)
end

local function build_meta(overrides)
    local meta = {
        mode           = 0,
        user_unique_id = 0,
        type           = 0,
        method         = 0,
        sequence       = 0,
        compress_type  = 0,
    }
    for k, v in pairs(overrides or {}) do
        meta[k] = v
    end
    return net.BuildMeta(meta)
end

-- ── 1. Connect + IsConnected ───────────────────────────────────────
T.test("connect and isConnected", function()
    ensure_nats()
    T.assert_true(nats.IsConnected(), "nats.IsConnected() should be true")
end, { timeout_ms = 8000 })

-- ── 2. 原始字节 Pub/Sub + Meta 往返 ────────────────────────────────
T.test("publish subscribe raw with meta", function()
    ensure_nats()
    local subject = env.unique("gb.lua.nats.basic")
    local done, got_meta, got_body = false, nil, nil

    nats.Subscribe(subject, function(meta_tbl, body_str, reply_to)
        got_meta, got_body = meta_tbl, body_str
        done = true
    end)

    nats.Publish(subject, build_meta({
        user_unique_id = 1234567,
        type           = 20001,
        method         = 3,
        sequence       = 77,
    }), "hello_nats_" .. env.run_id)

    T.wait_until(function() return done end, 5000, "nats pub/sub")
    T.assert_type(got_meta, "table")
    T.assert_eq(got_meta.type, 20001)
    T.assert_eq(got_meta.user_unique_id, 1234567)
    T.assert_eq(got_meta.method, 3)
    T.assert_eq(got_meta.sequence, 77)
    T.assert_eq(got_body, "hello_nats_" .. env.run_id)
end, { timeout_ms = 12000 })

-- ── 3. Request/Reply（回调风格） ───────────────────────────────────
T.test("request reply callback", function()
    ensure_nats()
    local subject = env.unique("gb.lua.nats.req")
    local got_request, reply_to_ok = false, false
    local reply_meta = build_meta({ type = 30001 })

    nats.Subscribe(subject, function(meta_tbl, body_str, reply_to)
        got_request = true
        if reply_to and reply_to ~= "" then
            reply_to_ok = true
            nats.Reply(reply_to, reply_meta, "pong_" .. tostring(body_str))
        end
    end)

    local done, got_err, got_body = false, nil, nil
    nats.AsyncRequest(subject, build_meta({ type = 30000 }), "ping_" .. env.run_id,
        function(err, body_str)
            done, got_err, got_body = true, err, body_str
        end, 4000)
    T.wait_until(function() return done end, 6000, "nats AsyncRequest")

    T.assert_true(got_request, "server handler should have received request")
    T.assert_true(reply_to_ok, "reply_to should be non-empty")
    T.assert_eq(got_err, "")
    T.assert_eq(got_body, "pong_ping_" .. env.run_id)
end, { timeout_ms = 15000 })

-- ── 4. Await 协程风格 ──────────────────────────────────────────────
T.test("await request coroutine", function()
    ensure_nats()
    local subject = env.unique("gb.lua.nats.await")
    local reply_meta = build_meta({ type = 30003 })

    nats.Subscribe(subject, function(meta_tbl, body_str, reply_to)
        if reply_to and reply_to ~= "" then
            nats.Reply(reply_to, reply_meta, "await_" .. tostring(body_str))
        end
    end)

    local err, body_str = nats.Await("Request", subject, build_meta({ type = 30002 }),
        "hello", 4000)
    T.assert_eq(err, "")
    T.assert_eq(body_str, "await_hello")
end, { timeout_ms = 15000 })

-- ── 5. msgpack 模式订阅 + 变参发布 ─────────────────────────────────
T.test("msgpack publish subscribe", function()
    ensure_nats()
    local subject = env.unique("gb.lua.nats.msgpack")
    local done, values = false, nil

    nats.Subscribe(subject, function(meta_tbl, vals, reply_to)
        values = vals
        done = true
    end, "msgpack")

    nats.Publish(subject, build_meta({ type = 40001 }), "alpha", 42, true)

    T.wait_until(function() return done end, 5000, "nats msgpack pub/sub")
    T.assert_type(values, "table")
    T.assert_eq(values[1], "alpha")
    T.assert_eq(values[2], 42)
    T.assert_eq(values[3], true)
end, { timeout_ms = 12000 })

-- ── 6. 请求超时 → 错误回调 ─────────────────────────────────────────
T.test("request timeout error", function()
    ensure_nats()
    local subject = env.unique("gb.lua.nats.no_responder")

    local done, got_err = false, nil
    nats.AsyncRequest(subject, build_meta({ type = 50001 }), "nobody_home",
        function(err, body_str)
            done, got_err = true, err
        end, 300)

    T.wait_until(function() return done end, 4000, "nats timeout callback")
    T.assert_ne(got_err, "", "request without responder must time out with error")
end, { timeout_ms = 10000 })

-- ── 7. QueueSubscribe 队列组负载均衡 + 与广播同 subject 共存 ──────────
-- 同一 subject 上同时挂：1 个广播订阅（每条都要收到）+ 2 个同队列组成员
-- （合计每条只处理一次）。覆盖按订阅 ID 分发修复的同 subject 多订阅覆盖。
T.test("queue subscribe load balances and coexists with broadcast", function()
    ensure_nats()
    local subject = env.unique("gb.lua.nats.queue")
    local queue = "lua-q-" .. env.run_id
    local bcast, q1, q2 = 0, 0, 0

    nats.Subscribe(subject, function(meta_tbl, body_str, reply_to)
        bcast = bcast + 1
    end)
    nats.QueueSubscribe(subject, queue, function(meta_tbl, body_str, reply_to)
        q1 = q1 + 1
    end)
    nats.QueueSubscribe(subject, queue, function(meta_tbl, body_str, reply_to)
        q2 = q2 + 1
    end)

    local total = 10
    for i = 1, total do
        nats.Publish(subject, build_meta({ sequence = i }), "queue_" .. i)
    end

    T.wait_until(function() return bcast >= total and (q1 + q2) >= total end,
        5000, "queue subscribe delivery")
    T.assert_eq(bcast, total, "broadcast subscriber should receive every message")
    T.assert_eq(q1 + q2, total, "queue members together should receive each message once")
end, { timeout_ms = 15000 })

-- ── 8. SubscribeSharded：分片槽位登记与同槽位替换 ───────────────────
-- 单测 runner 只有主线程 Worker（NormalWorkerCount==0）：分片订阅登记即自动
-- 激活，所有消息回退到槽位 0 的处理器执行；同槽位再次登记会替换处理器，
-- 进程级仍只建一条 NATS 订阅。
T.test("subscribe sharded registers slot and replaces handler", function()
    ensure_nats()
    local subject = env.unique("gb.lua.nats.sharded")
    local queue = "lua-shard-" .. env.run_id
    local a, b = 0, 0

    nats.SubscribeSharded(subject, queue, function(meta_tbl, body_str, reply_to)
        a = a + 1
    end)

    for i = 1, 4 do
        nats.Publish(subject, build_meta({ user_unique_id = 1000 + i }), "sh_a_" .. i)
    end
    T.wait_until(function() return a >= 4 end, 5000, "sharded subscribe delivery")
    T.assert_eq(a, 4, "all keyed messages delivered to the registered worker slot")

    -- 同 Worker 槽位重登记：槽位处理器被替换，不新增订阅
    nats.SubscribeSharded(subject, queue, function(meta_tbl, body_str, reply_to)
        b = b + 1
    end)
    for i = 1, 3 do
        nats.Publish(subject, build_meta({ user_unique_id = 0 }), "sh_b_" .. i)
    end
    T.wait_until(function() return b >= 3 end, 5000, "sharded replaced handler delivery")
    T.assert_eq(b, 3, "replaced handler receives key==0 messages")
    T.assert_eq(a, 4, "old slot handler must not receive after replacement")
end, { timeout_ms = 20000 })
