-- =====================================================================
-- unit_tests/nats_test.lua
--
-- NATS Lua 绑定测试（发布订阅 + 请求响应 + Await 协程）。
-- 被 test/unit_tests/nats_test.cpp 以绝对路径加载。
--
-- 约定：
--   nats_state 表汇报结果（.done / .ok / .msg）
--   错误约定：回调首参 err，"" 表示成功。
--   Meta 构造使用 net.BuildMeta({mode=, user_unique_id=, type=, ...})。
-- =====================================================================

nats_state = { done = false, ok = false, msg = "" }

local function reset_nats()
    nats_state.done = false
    nats_state.ok   = false
    nats_state.msg  = ""
end

-- ── 1. Connect + IsConnected ───────────────────────────────────────
function test_nats_connect()
    reset_nats()
    local ret = nats.Connect("nats://192.168.31.186:4222")
    nats_state.done = true
    if ret ~= 0 then
        nats_state.msg = "Connect returned " .. tostring(ret)
    elseif not nats.IsConnected() then
        nats_state.msg = "IsConnected returned false"
    else
        nats_state.ok  = true
        nats_state.msg = "ok"
    end
end

-- ── 2. 发布订阅（原始字节 + Meta 往返） ────────────────────────────
function test_nats_publish_subscribe()
    reset_nats()
    local subject = "unit_test.nats.basic"

    local function on_msg(meta_tbl, body_str, reply_to)
        nats_state.done = true
        if body_str ~= "hello_nats" then
            nats_state.msg = "body mismatch: '" .. tostring(body_str) .. "'"
        elseif meta_tbl.type ~= 10001 or meta_tbl.user_unique_id ~= 12345 then
            nats_state.msg = "meta mismatch: type=" .. tostring(meta_tbl.type)
                .. " uid=" .. tostring(meta_tbl.user_unique_id)
        else
            nats_state.ok  = true
            nats_state.msg = "ok"
        end
    end

    nats.Subscribe(subject, on_msg)

    -- 等订阅生效后发布
    local meta = net.BuildMeta({
        mode           = 0,
        user_unique_id = 12345,
        type           = 10001,
        method         = 0,
        sequence       = 0,
        compress_type  = 0
    })
    print("[nats_test] BuildMeta ok, meta type: " .. type(meta))
    local parsed = net.ParseMeta(meta)
    print("[nats_test] ParseMeta ok, parsed type: " .. type(parsed))
    nats.Publish(subject, meta, "hello_nats")
    print("[nats_test] Publish ok")
end

-- ── 3. 请求/响应（Subscribe 内 Reply + AsyncRequest） ──────────────
function test_nats_request_reply()
    reset_nats()
    local subject = "unit_test.nats.req"

    local function on_req(meta_tbl, body_str, reply_to)
        if reply_to == nil or reply_to == "" then
            nats_state.msg = "reply_to is empty in handler"
            nats_state.done = true
            return
        end
        local meta = net.BuildMeta({
            mode           = 0,
            user_unique_id = 0,
            type           = 0,
            method         = 0,
            sequence       = 0,
            compress_type  = 0
        })
        nats.Reply(reply_to, meta, "pong_" .. body_str)
    end

    nats.Subscribe(subject, on_req)

    -- 稍等订阅生效后发起请求
    local req_meta = net.BuildMeta({
        mode           = 0,
        user_unique_id = 0,
        type           = 0,
        method         = 0,
        sequence       = 0,
        compress_type  = 0
    })
    nats.AsyncRequest(subject, req_meta, "ping", function(err, body_str)
        nats_state.done = true
        if err ~= "" then
            nats_state.msg = "AsyncRequest error: " .. err
        elseif body_str ~= "pong_ping" then
            nats_state.msg = "response mismatch: '" .. tostring(body_str) .. "'"
        else
            nats_state.ok  = true
            nats_state.msg = "ok"
        end
    end, 3000)
end

-- ── 4. Await 协程风格（Request） ───────────────────────────────────
function test_nats_await()
    reset_nats()
    local subject = "unit_test.nats.await_req"

    local function on_req(meta_tbl, body_str, reply_to)
        if reply_to == nil or reply_to == "" then
            nats_state.msg = "reply_to is empty in handler"
            nats_state.done = true
            return
        end
        local meta = net.BuildMeta({
            mode           = 0,
            user_unique_id = 0,
            type           = 0,
            method         = 0,
            sequence       = 0,
            compress_type  = 0
        })
        nats.Reply(reply_to, meta, "await_" .. body_str)
    end

    nats.Subscribe(subject, on_req)

    local co = coroutine.create(function()
        local req_meta = net.BuildMeta({
            mode           = 0,
            user_unique_id = 0,
            type           = 0,
            method         = 0,
            sequence       = 0,
            compress_type  = 0
        })
        local err, body_str = nats.Await("Request", subject, req_meta, "hello", 3000)
        if err ~= "" then
            nats_state.msg  = "Await Request error: " .. err
            nats_state.done = true
            return
        end
        if body_str ~= "await_hello" then
            nats_state.msg = "Await response mismatch: '" .. tostring(body_str) .. "'"
        else
            nats_state.ok  = true
            nats_state.msg = "ok"
        end
        nats_state.done = true
    end)

    coroutine.resume(co)
end
