-- =====================================================================
-- unit_tests/etcd_test.lua
--
-- ETCD Lua 绑定测试（KV + 租约 + Watch + Await 协程）。
-- 被 test/unit_tests/etcd_test.cpp 以绝对路径加载。
--
-- 约定：
--   etcd_state 表汇报结果（.done / .ok / .msg）
--   KV/租约回调首参为错误串（"" 成功）；Watch 回调首参为错误码（0 成功）。
-- =====================================================================

etcd_state = { done = false, ok = false, msg = "" }

local function reset_etcd()
    etcd_state.done = false
    etcd_state.ok   = false
    etcd_state.msg  = ""
end

-- ── 1. Connect + IsConnected ───────────────────────────────────────
function test_etcd_connect()
    reset_etcd()
    local ret = etcd.Connect("http://192.168.31.186:2379")
    etcd_state.done = true
    if ret ~= 0 then
        etcd_state.msg = "Connect returned " .. tostring(ret)
    elseif not etcd.IsConnected() then
        etcd_state.msg = "IsConnected returned false"
    else
        etcd_state.ok  = true
        etcd_state.msg = "ok"
    end
end

-- ── 2. AsyncPut / AsyncGet / AsyncModify / AsyncRm ─────────────────
function test_etcd_kv()
    reset_etcd()
    local key = "/unit_test/etcd/kv"
    local val = "v1_" .. math.random(10000, 99999)

    etcd.AsyncRm(key, function()
        etcd.AsyncPut(key, val, function(err)
            if err ~= "" then
                etcd_state.msg  = "Put error: " .. err
                etcd_state.done = true
                return
            end
            etcd.AsyncGet(key, function(err2, got)
                if err2 ~= "" then
                    etcd_state.msg  = "Get error: " .. err2
                    etcd_state.done = true
                    return
                end
                if got ~= val then
                    etcd_state.msg = "Get mismatch: '" .. tostring(got) .. "'"
                    etcd_state.done = true
                    return
                end
                etcd.AsyncModify(key, "v2", function(err3)
                    if err3 ~= "" then
                        etcd_state.msg  = "Modify error: " .. err3
                        etcd_state.done = true
                        return
                    end
                    etcd.AsyncGet(key, function(err4, got2)
                        if err4 ~= "" then
                            etcd_state.msg  = "Get2 error: " .. err4
                            etcd_state.done = true
                            return
                        end
                        if got2 ~= "v2" then
                            etcd_state.msg = "Modify result mismatch: '" .. tostring(got2) .. "'"
                            etcd_state.done = true
                            return
                        end
                        etcd.AsyncRm(key, function(err5)
                            etcd_state.done = true
                            if err5 ~= "" then
                                etcd_state.msg = "Rm error: " .. err5
                            else
                                etcd_state.ok  = true
                                etcd_state.msg = "ok"
                            end
                        end)
                    end)
                end)
            end)
        end)
    end)
end

-- ── 3. AsyncAdd（键已存在报错） ────────────────────────────────────
function test_etcd_add()
    reset_etcd()
    local key = "/unit_test/etcd/add"

    etcd.AsyncRm(key, function()
        etcd.AsyncAdd(key, "first", function(err)
            if err ~= "" then
                etcd_state.msg  = "Add (new key) error: " .. err
                etcd_state.done = true
                return
            end
            -- 再次 Add 应失败（KeyAlreadyExists）
            etcd.AsyncAdd(key, "second", function(err2)
                etcd_state.done = true
                if err2 == "" then
                    etcd_state.msg = "Add on existing key should fail"
                else
                    etcd_state.ok  = true
                    etcd_state.msg = "ok (duplicate rejected)"
                end
            end)
        end)
    end)
end

-- ── 4. AsyncLs ─────────────────────────────────────────────────────
function test_etcd_ls()
    reset_etcd()
    local dir = "/unit_test/etcd/dir"

    etcd.AsyncRm(dir, function()
        etcd.AsyncPut(dir .. "/a", "1", function()
            etcd.AsyncPut(dir .. "/b", "2", function(err)
                if err ~= "" then
                    etcd_state.msg  = "Put error: " .. err
                    etcd_state.done = true
                    return
                end
                etcd.AsyncLs(dir, function(err2, keys)
                    etcd_state.done = true
                    if err2 ~= "" then
                        etcd_state.msg = "Ls error: " .. err2
                    elseif keys == nil or #keys ~= 2 then
                        etcd_state.msg = "Ls expected 2 keys, got " .. tostring(keys and #keys or 0)
                    else
                        etcd_state.ok  = true
                        etcd_state.msg = "ok"
                    end
                end)
            end)
        end)
    end)
end

-- ── 5. AsyncLeaseGrant + AsyncLeaseRevoke ──────────────────────────
function test_etcd_lease()
    reset_etcd()

    etcd.AsyncLeaseGrant(10, function(lease)
        if lease == nil then
            etcd_state.msg  = "LeaseGrant returned nil"
            etcd_state.done = true
            return
        end
        if lease.error_code ~= 0 then
            etcd_state.msg  = "LeaseGrant error_code " .. tostring(lease.error_code)
            etcd_state.done = true
            return
        end
        if lease.lease_id <= 0 then
            etcd_state.msg  = "LeaseGrant lease_id invalid: " .. tostring(lease.lease_id)
            etcd_state.done = true
            return
        end
        if lease.ttl <= 0 then
            etcd_state.msg  = "LeaseGrant ttl invalid: " .. tostring(lease.ttl)
            etcd_state.done = true
            return
        end

        etcd.AsyncLeaseRevoke(lease.lease_id, function(err)
            etcd_state.done = true
            if err ~= "" then
                etcd_state.msg = "LeaseRevoke error: " .. err
            else
                etcd_state.ok  = true
                etcd_state.msg = "ok"
            end
        end)
    end)
end

-- ── 6. Watch（Put 事件） ───────────────────────────────────────────
function test_etcd_watch()
    reset_etcd()
    local key = "/unit_test/etcd/watch"

    local function on_event(err_code, events)
        etcd_state.done = true
        if err_code ~= 0 then
            etcd_state.msg = "Watch error code: " .. tostring(err_code)
            return
        end
        if events == nil or #events == 0 then
            etcd_state.msg = "Watch received 0 events"
            return
        end
        local ev = events[1]
        if ev.type ~= 0 then
            etcd_state.msg = "Watch event type expected 0(Put), got " .. tostring(ev.type)
        elseif ev.key ~= key then
            etcd_state.msg = "Watch event key mismatch: " .. tostring(ev.key)
        elseif ev.value ~= "watch_val" then
            etcd_state.msg = "Watch event value mismatch: " .. tostring(ev.value)
        else
            etcd_state.ok  = true
            etcd_state.msg = "ok"
        end
    end

    etcd.AsyncRm(key, function()
        local watch_id = etcd.Watch(key, false, on_event)
        if watch_id <= 0 then
            etcd_state.msg  = "Watch returned invalid id: " .. tostring(watch_id)
            etcd_state.done = true
            return
        end
        etcd.AsyncPut(key, "watch_val", function(err)
            if err ~= "" then
                etcd_state.msg  = "Watch trigger Put error: " .. err
                etcd_state.done = true
                return
            end
            -- 事件回调负责置 done
        end)
    end)
end

-- ── 7. Await 协程风格（Put/Get/Ls） ────────────────────────────────
function test_etcd_await()
    reset_etcd()
    local co = coroutine.create(function()
        local key = "/unit_test/etcd/await"
        local val = "await_v1"

        local err = etcd.Await("Rm", key)
        local err2 = etcd.Await("Put", key, val)
        if err2 ~= "" then
            etcd_state.msg  = "Await Put error: " .. err2
            etcd_state.done = true
            return
        end

        local err3, got = etcd.Await("Get", key)
        if err3 ~= "" then
            etcd_state.msg  = "Await Get error: " .. err3
            etcd_state.done = true
            return
        end

        local err4, keys = etcd.Await("Ls", "/unit_test/etcd")
        if err4 ~= "" then
            etcd_state.msg  = "Await Ls error: " .. err4
            etcd_state.done = true
            return
        end

        if got ~= val then
            etcd_state.msg = "Await Get mismatch: '" .. tostring(got) .. "'"
        elseif keys == nil or #keys == 0 then
            etcd_state.msg = "Await Ls returned 0 keys"
        else
            etcd_state.ok  = true
            etcd_state.msg = "ok"
        end
        etcd_state.done = true
    end)

    coroutine.resume(co)
end
