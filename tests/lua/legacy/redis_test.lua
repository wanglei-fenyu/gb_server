-- =====================================================================
-- unit_tests/redis_test.lua
--
-- Redis Lua 绑定测试（回调风格 + Await 协程风格）。
-- 历史遗留脚本：原由旧 test/ 目标以绝对路径加载，现保留作参考。
--
-- 约定（与 db_test_lua_redis_pg.lua 一致）：
--   每个 test_* 函数使用全局 redis_state 表汇报结果：
--     .done = false → C++ 驱动轮询 ProcessFrame 直到 .done == true
--     .ok   = bool   → 测试是否通过
--     .msg  = string → 结果描述
--   错误约定：回调首参 err，"" 表示成功。
-- =====================================================================

redis_state = { done = false, ok = false, msg = "" }

-- 初始化 Redis 连接池（必须在任意 Async* 之前调用）
local connect_ok = redis.Connect({
    host      = "127.0.0.1",
    port      = 6379,
    password  = os.getenv("GB_REDIS_PASSWORD") or "",
    db        = 0,
    pool_size = 2,
    timeout   = 5000
})
if not connect_ok then
    redis_state.msg = "redis.Connect failed"
end

local function reset_redis()
    redis_state.done = false
    redis_state.ok   = false
    redis_state.msg  = ""
end

-- ── 1. AsyncPing ────────────────────────────────────────────────────
function test_redis_ping()
    reset_redis()
    redis.AsyncPing(function(err, ok)
        redis_state.done = true
        if err ~= "" then
            redis_state.msg = "AsyncPing error: " .. err
        elseif not ok then
            redis_state.msg = "AsyncPing returned false"
        else
            redis_state.ok  = true
            redis_state.msg = "ok"
        end
    end)
end

-- ── 2. AsyncSet + AsyncGet + AsyncExists + AsyncDel ────────────────
function test_redis_kv()
    reset_redis()
    local key = "unit_test_redis_kv"
    local val = "hello_" .. math.random(10000, 99999)

    redis.AsyncDel(key, function()
        redis.AsyncSet(key, val, function(err)
            if err ~= "" then
                redis_state.msg  = "AsyncSet error: " .. err
                redis_state.done = true
                return
            end
            redis.AsyncGet(key, function(err2, got)
                if err2 ~= "" then
                    redis_state.msg = "AsyncGet error: " .. err2
                    redis_state.done = true
                    return
                end
                if got ~= val then
                    redis_state.msg = "value mismatch: got '" .. tostring(got) .. "'"
                    redis_state.done = true
                    return
                end
                redis.AsyncExists(key, function(err3, exists)
                    redis_state.done = true
                    if err3 ~= "" then
                        redis_state.msg = "AsyncExists error: " .. err3
                    elseif not exists then
                        redis_state.msg = "key should exist after set"
                    else
                        redis_state.ok  = true
                        redis_state.msg = "ok"
                    end
                end)
            end)
        end)
    end)
end

-- ── 3. AsyncHSet + AsyncHGet + AsyncHDel ───────────────────────────
function test_redis_hash()
    reset_redis()
    local key   = "unit_test_redis_hash"
    local field = "title"
    local val   = "hello_hash"

    redis.AsyncHDel(key, field, function()
        redis.AsyncHSet(key, field, val, function(err)
            if err ~= "" then
                redis_state.msg  = "AsyncHSet error: " .. err
                redis_state.done = true
                return
            end
            redis.AsyncHGet(key, field, function(err2, hval)
                redis_state.done = true
                if err2 ~= "" then
                    redis_state.msg = "AsyncHGet error: " .. err2
                elseif hval ~= val then
                    redis_state.msg = "HGet mismatch: " .. tostring(hval)
                else
                    redis_state.ok  = true
                    redis_state.msg = "ok"
                end
            end)
        end)
    end)
end

-- ── 4. AsyncLPush / AsyncLLen / AsyncLPop ──────────────────────────
function test_redis_list()
    reset_redis()
    local key = "unit_test_redis_list"

    redis.AsyncDel(key, function()
        redis.AsyncLPush(key, "c", function()
            redis.AsyncLPush(key, "b", function()
                redis.AsyncLPush(key, "a", function(err, n)
                    if err ~= "" then
                        redis_state.msg  = "LPush error: " .. err
                        redis_state.done = true
                        return
                    end
                    if n ~= 3 then
                        redis_state.msg = "LPush len expected 3, got " .. tostring(n)
                        redis_state.done = true
                        return
                    end
                    redis.AsyncLLen(key, function(err2, len)
                        if err2 ~= "" then
                            redis_state.msg  = "LLen error: " .. err2
                            redis_state.done = true
                            return
                        end
                        if len ~= 3 then
                            redis_state.msg = "LLen expected 3, got " .. tostring(len)
                            redis_state.done = true
                            return
                        end
                        redis.AsyncLPop(key, function(err3, val)
                            redis_state.done = true
                            if err3 ~= "" then
                                redis_state.msg = "LPop error: " .. err3
                            elseif val ~= "a" then
                                redis_state.msg = "LPop expected 'a', got '" .. tostring(val) .. "'"
                            else
                                redis_state.ok  = true
                                redis_state.msg = "ok"
                            end
                        end)
                    end)
                end)
            end)
        end)
    end)
end

-- ── 5. AsyncZAdd / AsyncZRange / AsyncZScore ───────────────────────
function test_redis_zset()
    reset_redis()
    local key = "unit_test_redis_zset"

    redis.AsyncDel(key, function()
        redis.AsyncZAdd(key, 10.0, "m_a", function()
            redis.AsyncZAdd(key, 20.0, "m_b", function(err)
                if err ~= "" then
                    redis_state.msg  = "ZAdd error: " .. err
                    redis_state.done = true
                    return
                end
                redis.AsyncZRange(key, 0, -1, false, function(err2, members)
                    if err2 ~= "" then
                        redis_state.msg  = "ZRange error: " .. err2
                        redis_state.done = true
                        return
                    end
                    if members == nil or #members ~= 2 then
                        redis_state.msg = "ZRange expected 2 members, got " .. tostring(#members)
                        redis_state.done = true
                        return
                    end
                    redis.AsyncZScore(key, "m_b", function(err3, score)
                        redis_state.done = true
                        if err3 ~= "" then
                            redis_state.msg = "ZScore error: " .. err3
                        elseif score ~= 20.0 then
                            redis_state.msg = "ZScore expected 20, got " .. tostring(score)
                        else
                            redis_state.ok  = true
                            redis_state.msg = "ok"
                        end
                    end)
                end)
            end)
        end)
    end)
end

-- ── 6. AsyncIncr / AsyncIncrBy ─────────────────────────────────────
function test_redis_incr()
    reset_redis()
    local key = "unit_test_redis_incr"

    redis.AsyncDel(key, function()
        redis.AsyncIncr(key, function(err, n)
            if err ~= "" then
                redis_state.msg  = "AsyncIncr error: " .. err
                redis_state.done = true
                return
            end
            if n ~= 1 then
                redis_state.msg = "Incr expected 1, got " .. tostring(n)
                redis_state.done = true
                return
            end
            redis.AsyncIncrBy(key, 5, function(err2, n2)
                redis_state.done = true
                if err2 ~= "" then
                    redis_state.msg = "IncrBy error: " .. err2
                elseif n2 ~= 6 then
                    redis_state.msg = "IncrBy expected 6, got " .. tostring(n2)
                else
                    redis_state.ok  = true
                    redis_state.msg = "ok"
                end
            end)
        end)
    end)
end

-- ── 7. AsyncExpire / AsyncTTL ──────────────────────────────────────
function test_redis_expire_ttl()
    reset_redis()
    local key = "unit_test_redis_ttl"

    redis.AsyncSet(key, "tmp", function(err)
        if err ~= "" then
            redis_state.msg  = "Set error: " .. err
            redis_state.done = true
            return
        end
        redis.AsyncExpire(key, 100, function(err2)
            if err2 ~= "" then
                redis_state.msg  = "Expire error: " .. err2
                redis_state.done = true
                return
            end
            redis.AsyncTTL(key, function(err3, ttl)
                redis_state.done = true
                if err3 ~= "" then
                    redis_state.msg = "TTL error: " .. err3
                elseif ttl <= 0 then
                    redis_state.msg = "TTL should be > 0, got " .. tostring(ttl)
                else
                    redis_state.ok  = true
                    redis_state.msg = "ok (ttl=" .. tostring(ttl) .. ")"
                end
            end)
        end)
    end)
end

-- ── 8. AsyncCall (泛型命令) ────────────────────────────────────────
function test_redis_async_call()
    reset_redis()
    redis.AsyncCall("PING", function(err, result)
        redis_state.done = true
        if err ~= "" then
            redis_state.msg = "AsyncCall PING error: " .. err
        else
            redis_state.ok  = true
            redis_state.msg = "ok"
        end
    end)
end

-- ── 9. Await 协程风格（Set/Get/Incr） ─────────────────────────────
function test_redis_await()
    reset_redis()
    local co = coroutine.create(function()
        local key = "unit_test_redis_await"
        local val = "coro_value"

        local err = redis.Await("Del", key)
        if err ~= "" then
            redis_state.msg  = "Await Del error: " .. err
            redis_state.done = true
            return
        end

        local err2 = redis.Await("Set", key, val)
        if err2 ~= "" then
            redis_state.msg  = "Await Set error: " .. err2
            redis_state.done = true
            return
        end

        local err3, got = redis.Await("Get", key)
        if err3 ~= "" then
            redis_state.msg  = "Await Get error: " .. err3
            redis_state.done = true
            return
        end

        -- INCR 前先删键：上面刚 SET 了字符串值，直接 INCR 会报
        -- "ERR value is not an integer or out of range"（Redis 语义）。
        local err_del = redis.Await("Del", key)
        if err_del ~= "" then
            redis_state.msg  = "Await Del(2) error: " .. err_del
            redis_state.done = true
            return
        end

        local err4, n = redis.Await("Incr", key)
        if err4 ~= "" then
            redis_state.msg  = "Await Incr error: " .. err4
            redis_state.done = true
            return
        end

        if got ~= val then
            redis_state.msg = "Await Get mismatch: '" .. tostring(got) .. "'"
        elseif n ~= 1 then
            redis_state.msg = "Await Incr expected 1, got " .. tostring(n)
        else
            redis_state.ok  = true
            redis_state.msg = "ok"
        end
        redis_state.done = true
    end)

    coroutine.resume(co)
end
