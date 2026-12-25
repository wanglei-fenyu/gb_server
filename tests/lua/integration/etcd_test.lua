-- ============================================================================
-- tests/lua/integration/etcd_test.lua
--
-- ETCD Lua 绑定集成测试（依赖外部 ETCD，由 .env / GB_TEST_* 提供:2379）。
-- 覆盖：Connect/IsConnected、KV Put/Get/Modify/Rm/Add、
--       Ls/Rmdir、LeaseGrant/LeaseRevoke、Watch/CancelWatch、Await 协程风格。
--
-- 约定：KV/租约回调首参为错误串（"" 成功）；Watch 回调首参为错误码（0 成功）。
-- ============================================================================

local T   = luatest
local env = dofile(_gb_lua_root .. "/lib/env.lua")

local function ekey(name)
    return "/gb_test/lua/" .. env.run_id .. "/" .. name
end

local function ensure_etcd()
    if etcd.IsConnected() then
        return
    end
    local ret = etcd.Connect(env.etcd_url)
    T.assert_eq(ret, 0, "etcd.Connect failed: " .. env.etcd_url)
end

-- 简化回调：返回 err
local function etcd_call(method, ...)
    local args   = { ... }
    local done   = false
    local r1, r2 = nil, nil
    args[#args + 1] = function(a, b)
        done = true
        r1, r2 = a, b
    end
    etcd["Async" .. method](table.unpack(args))
    T.wait_until(function() return done end, 6000, "etcd Async" .. method)
    return r1, r2
end

-- ── 1. Connect + IsConnected ───────────────────────────────────────
T.test("connect and isConnected", function()
    ensure_etcd()
    T.assert_true(etcd.IsConnected(), "etcd.IsConnected() should be true")
end, { timeout_ms = 8000 })

-- ── 2. KV: Put / Get / Modify / Rm ─────────────────────────────────
T.test("kv put get modify rm", function()
    ensure_etcd()
    local key = ekey("kv")
    local val = "v1_" .. env.run_id

    -- 清理历史残留
    etcd_call("Rm", key)

    T.assert_eq(etcd_call("Put", key, val), "")

    local err, got = etcd_call("Get", key)
    T.assert_eq(err, "")
    T.assert_eq(got, val)

    T.assert_eq(etcd_call("Modify", key, "v2"), "")
    local err2, got2 = etcd_call("Get", key)
    T.assert_eq(err2, "")
    T.assert_eq(got2, "v2")

    T.assert_eq(etcd_call("Rm", key), "")

    -- 删除后 Get 返回非空错误（KeyNotFound）
    local err3, got3 = etcd_call("Get", key)
    T.assert_ne(err3, "", "Get on missing key must return error")
    T.assert_nil(got3, "Get on missing key returns nil value")

    -- 对不存在键 Modify 应报错
    local err4 = etcd_call("Modify", key, "v3")
    T.assert_ne(err4, "", "Modify on missing key must return error")
end, { timeout_ms = 15000 })

-- ── 3. Add（仅当键不存在） ─────────────────────────────────────────
T.test("add only when absent", function()
    ensure_etcd()
    local key = ekey("add")
    etcd_call("Rm", key)

    T.assert_eq(etcd_call("Add", key, "first"), "")

    -- 重复 Add 必须失败（KeyAlreadyExists）
    local err = etcd_call("Add", key, "second")
    T.assert_ne(err, "", "Add on existing key must fail")

    local get_err, got = etcd_call("Get", key)
    T.assert_eq(get_err, "")
    T.assert_eq(got, "first", "value must remain unchanged after failed Add")

    T.assert_eq(etcd_call("Rm", key), "")
end, { timeout_ms = 15000 })

-- ── 4. Ls + Rmdir（目录） ───────────────────────────────────────────
T.test("ls and rmdir", function()
    ensure_etcd()
    local dir  = ekey("dir")
    local dir2 = ekey("dir2")

    etcd_call("Rmdir", dir, true)
    etcd_call("Rmdir", dir2, true)

    T.assert_eq(etcd_call("Put", dir .. "/a", "1"), "")
    T.assert_eq(etcd_call("Put", dir .. "/b", "2"), "")

    local err, keys = etcd_call("Ls", dir)
    T.assert_eq(err, "")
    T.assert_type(keys, "table")
    T.assert_eq(#keys, 2, "Ls should return 2 keys")

    -- 递归删除非空目录
    T.assert_eq(etcd_call("Rmdir", dir, true), "")
    local err2, keys2 = etcd_call("Ls", dir)
    -- 目录删除后 Ls 返回空表（或错误，取决于 etcd 语义），不得再包含子键
    if err2 == "" and keys2 then
        T.assert_eq(#keys2, 0, "deleted dir must be empty")
    end
end, { timeout_ms = 15000 })

-- ── 5. 租约：Grant + Revoke ─────────────────────────────────────────
T.test("lease grant and revoke", function()
    ensure_etcd()

    local done, lease = false, nil
    etcd.AsyncLeaseGrant(10, function(r)
        done, lease = true, r
    end)
    T.wait_until(function() return done end, 6000, "LeaseGrant")

    T.assert_type(lease, "table")
    T.assert_eq(lease.error_code, 0)
    T.assert_true(lease.lease_id > 0, "lease_id should be positive")
    T.assert_true(lease.ttl > 0, "ttl should be positive")

    local done2, err = false, nil
    etcd.AsyncLeaseRevoke(lease.lease_id, function(e)
        done2, err = true, e
    end)
    T.wait_until(function() return done2 end, 6000, "LeaseRevoke")
    T.assert_eq(err, "")
end, { timeout_ms = 15000 })

-- ── 6. Watch：监听 Put 事件并取消 ──────────────────────────────────
T.test("watch put event and cancel", function()
    ensure_etcd()
    local key = ekey("watch")
    etcd_call("Rm", key)

    local events_seen = nil
    local watch_id = etcd.Watch(key, false, function(ec, events)
        if ec == 0 and events ~= nil then
            events_seen = events
        end
    end)
    T.assert_true(watch_id > 0, "Watch should return positive watch id")

    T.assert_eq(etcd_call("Put", key, "watch_val"), "")

    T.wait_until(function() return events_seen ~= nil end, 6000, "watch event")
    T.assert_type(events_seen, "table")
    T.assert_true(#events_seen >= 1, "expected at least 1 watch event")
    local ev = events_seen[1]
    T.assert_eq(ev.type, 0, "event type 0 = Put")
    T.assert_eq(ev.key, key)
    T.assert_eq(ev.value, "watch_val")

    etcd.CancelWatch(watch_id)
    etcd_call("Rm", key)
end, { timeout_ms = 15000 })

-- ── 7. Await 协程风格 ──────────────────────────────────────────────
T.test("await coroutine style", function()
    ensure_etcd()
    local key = ekey("await")
    local val = "await_v1"

    -- 键不存在时 Rm 返回 KeyNotFound(100)，忽略清理错误
    etcd.Await("Rm", key)
    T.assert_eq(etcd.Await("Put", key, val), "")

    local err, got = etcd.Await("Get", key)
    T.assert_eq(err, "")
    T.assert_eq(got, val)

    local err_ls, keys = etcd.Await("Ls", ekey("await"))
    if err_ls == "" then
        T.assert_type(keys, "table")
    end

    -- 重复 Add 通过 Await 返回错误串
    local err_add = etcd.Await("Add", key, "dup")
    T.assert_ne(err_add, "", "Await Add on existing key must fail")

    T.assert_eq(etcd.Await("Rm", key), "")

    local err_get, got2 = etcd.Await("Get", key)
    T.assert_ne(err_get, "")
    T.assert_nil(got2)
end, { timeout_ms = 15000 })
