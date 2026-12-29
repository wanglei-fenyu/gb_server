-- ============================================================================
-- tests/lua/integration/redis_test.lua
--
-- Redis Lua 绑定集成测试（依赖外部 Redis，由 .env / GB_TEST_* 提供:6379）。
-- 覆盖：Connect/Ping、String、Hash、List、ZSet、Expire/TTL、
--       泛型命令 AsyncCall / AsyncEval、Await 协程风格、错误语义。
--
-- 约定：所有回调签名 callback(err, ...)，err == "" 表示成功。
-- ============================================================================

local T   = luatest
local env = dofile(_gb_lua_root .. "/lib/env.lua")

local function ensure_redis()
    local ok = redis.Connect(env.redis)
    T.assert_true(ok, "redis.Connect failed (" .. env.redis.host .. ":" .. tostring(env.redis.port) .. ")")
end

-- 通用清理：同步等待删除完成，保证用例幂等
local function del_key(key)
    local done = false
    redis.AsyncDel(key, function() done = true end)
    T.wait_until(function() return done end, 4000, "cleanup del " .. key)
end

-- ── 1. Connect + Ping ──────────────────────────────────────────────
T.test("connect and ping", function()
    ensure_redis()
    T.assert_true(redis.IsHealthy(), "redis.IsHealthy() should be true after connect")

    local done, got_err, got_ok = false, nil, nil
    redis.AsyncPing(function(err, ok)
        done, got_err, got_ok = true, err, ok
    end)
    T.wait_until(function() return done end, 5000, "AsyncPing")
    T.assert_eq(got_err, "")
    T.assert_true(got_ok, "AsyncPing ok flag")
end, { timeout_ms = 10000 })

-- ── 2. String: Set/Get/Exists/Del ──────────────────────────────────
T.test("string set get exists del", function()
    ensure_redis()
    local key = env.key("kv")
    local val = "hello_lua_" .. env.run_id
    del_key(key)

    -- 缺失键 Exists 必须返回 false（覆盖 PostCbBool 传值回归）
    local done, got_err, got_exists = false, nil, nil
    redis.AsyncExists(key, function(err, exists)
        done, got_err, got_exists = true, err, exists
    end)
    T.wait_until(function() return done end, 4000, "Exists missing")
    T.assert_eq(got_err, "")
    T.assert_false(got_exists, "missing key must not exist")

    -- SET
    done, got_err = false, nil
    redis.AsyncSet(key, val, function(err)
        done, got_err = true, err
    end)
    T.wait_until(function() return done end, 4000, "Set")
    T.assert_eq(got_err, "")

    -- GET
    local got_val
    done, got_err, got_val = false, nil, nil
    redis.AsyncGet(key, function(err, v)
        done, got_err, got_val = true, err, v
    end)
    T.wait_until(function() return done end, 4000, "Get")
    T.assert_eq(got_err, "")
    T.assert_eq(got_val, val)

    -- EXISTS
    done, got_err, got_exists = false, nil, nil
    redis.AsyncExists(key, function(err, exists)
        done, got_err, got_exists = true, err, exists
    end)
    T.wait_until(function() return done end, 4000, "Exists")
    T.assert_eq(got_err, "")
    T.assert_true(got_exists, "key should exist after set")

    -- DEL 返回删除个数
    local deleted
    done, got_err, deleted = false, nil, nil
    redis.AsyncDel(key, function(err, n)
        done, got_err, deleted = true, err, n
    end)
    T.wait_until(function() return done end, 4000, "Del")
    T.assert_eq(got_err, "")
    T.assert_eq(deleted, 1)

    -- 删除后不存在
    done, got_err, got_exists = false, nil, nil
    redis.AsyncExists(key, function(err, exists)
        done, got_err, got_exists = true, err, exists
    end)
    T.wait_until(function() return done end, 4000, "Exists after del")
    T.assert_eq(got_err, "")
    T.assert_false(got_exists, "deleted key must not exist")
end, { timeout_ms = 10000 })

-- ── 3. SetEx + TTL + Expire ────────────────────────────────────────
T.test("setex expire ttl", function()
    ensure_redis()
    local key = env.key("ttl")
    del_key(key)

    local done, got_err = false, nil
    redis.AsyncSetEx(key, "v", 100, function(err)
        done, got_err = true, err
    end)
    T.wait_until(function() return done end, 4000, "SetEx")
    T.assert_eq(got_err, "")

    local ttl
    done, got_err, ttl = false, nil, nil
    redis.AsyncTTL(key, function(err, v)
        done, got_err, ttl = true, err, v
    end)
    T.wait_until(function() return done end, 4000, "TTL")
    T.assert_eq(got_err, "")
    T.assert_true(ttl > 0 and ttl <= 100, "SETEX ttl expected 1..100, got " .. tostring(ttl))

    -- Expire 重置 TTL 为 50
    done, got_err = false, nil
    redis.AsyncExpire(key, 50, function(err)
        done, got_err = true, err
    end)
    T.wait_until(function() return done end, 4000, "Expire")
    T.assert_eq(got_err, "")

    done, got_err, ttl = false, nil, nil
    redis.AsyncTTL(key, function(err, v)
        done, got_err, ttl = true, err, v
    end)
    T.wait_until(function() return done end, 4000, "TTL2")
    T.assert_eq(got_err, "")
    T.assert_true(ttl > 0 and ttl <= 50, "EXPIRE ttl expected 1..50, got " .. tostring(ttl))

    -- 不存在键 TTL 为 -2（Redis 语义）
    del_key(key)
    done, got_err, ttl = false, nil, nil
    redis.AsyncTTL(key, function(err, v)
        done, got_err, ttl = true, err, v
    end)
    T.wait_until(function() return done end, 4000, "TTL missing")
    T.assert_eq(got_err, "")
    T.assert_eq(ttl, -2)
end, { timeout_ms = 10000 })

-- ── 4. Incr / IncrBy ───────────────────────────────────────────────
T.test("incr and incrBy", function()
    ensure_redis()
    local key = env.key("incr")
    del_key(key)

    local done, got_err, n = false, nil, nil
    redis.AsyncIncr(key, function(err, v)
        done, got_err, n = true, err, v
    end)
    T.wait_until(function() return done end, 4000, "Incr")
    T.assert_eq(got_err, "")
    T.assert_eq(n, 1)

    done, got_err, n = false, nil, nil
    redis.AsyncIncrBy(key, 5, function(err, v)
        done, got_err, n = true, err, v
    end)
    T.wait_until(function() return done end, 4000, "IncrBy")
    T.assert_eq(got_err, "")
    T.assert_eq(n, 6)

    -- 对非整数值 INCR 应返回错误串而不是崩溃
    local skey = env.key("incr_bad")
    del_key(skey)
    local set_done = false
    redis.AsyncSet(skey, "text", function() set_done = true end)
    T.wait_until(function() return set_done end, 4000, "set bad")
    done, got_err, n = false, nil, nil
    redis.AsyncIncr(skey, function(err, v)
        done, got_err, n = true, err, v
    end)
    T.wait_until(function() return done end, 4000, "Incr bad value")
    T.assert_ne(got_err, "", "INCR on non-integer must report error")
    del_key(skey)
    del_key(key)
end, { timeout_ms = 10000 })

-- ── 5. Hash ────────────────────────────────────────────────────────
T.test("hash operations", function()
    ensure_redis()
    local key = env.key("hash")
    del_key(key)

    local function hset(field, value)
        local done, err_out = false, nil
        redis.AsyncHSet(key, field, value, function(err)
            done, err_out = true, err
        end)
        T.wait_until(function() return done end, 4000, "HSet " .. field)
        T.assert_eq(err_out, "")
    end
    hset("f1", "v1")
    hset("f2", "v2")

    local done, got_err, val = false, nil, nil
    redis.AsyncHGet(key, "f2", function(err, v)
        done, got_err, val = true, err, v
    end)
    T.wait_until(function() return done end, 4000, "HGet")
    T.assert_eq(got_err, "")
    T.assert_eq(val, "v2")

    local len
    done, got_err, len = false, nil, nil
    redis.AsyncHLen(key, function(err, v)
        done, got_err, len = true, err, v
    end)
    T.wait_until(function() return done end, 4000, "HLen")
    T.assert_eq(got_err, "")
    T.assert_eq(len, 2)

    local keys, vals
    done, got_err, keys = false, nil, nil
    redis.AsyncHKeys(key, function(err, v)
        done, got_err, keys = true, err, v
    end)
    T.wait_until(function() return done end, 4000, "HKeys")
    T.assert_eq(got_err, "")
    T.assert_type(keys, "table")
    local key_set = {}
    for _, k in ipairs(keys) do key_set[k] = true end
    T.assert_true(key_set["f1"] and key_set["f2"], "HKeys should contain f1 and f2")

    done, got_err, vals = false, nil, nil
    redis.AsyncHVals(key, function(err, v)
        done, got_err, vals = true, err, v
    end)
    T.wait_until(function() return done end, 4000, "HVals")
    T.assert_eq(got_err, "")
    T.assert_type(vals, "table")
    T.assert_eq(#vals, 2)

    local deleted
    done, got_err, deleted = false, nil, nil
    redis.AsyncHDel(key, "f1", function(err, n)
        done, got_err, deleted = true, err, n
    end)
    T.wait_until(function() return done end, 4000, "HDel")
    T.assert_eq(got_err, "")
    T.assert_eq(deleted, 1)

    done, got_err, len = false, nil, nil
    redis.AsyncHLen(key, function(err, v)
        done, got_err, len = true, err, v
    end)
    T.wait_until(function() return done end, 4000, "HLen2")
    T.assert_eq(got_err, "")
    T.assert_eq(len, 1)

    del_key(key)
end, { timeout_ms = 15000 })

-- ── 6. List ────────────────────────────────────────────────────────
T.test("list operations", function()
    ensure_redis()
    local key = env.key("list")
    del_key(key)

    local function push(fn, value, expect_len)
        local done, err_out, n = false, nil, nil
        redis[fn](key, value, function(err, v)
            done, err_out, n = true, err, v
        end)
        T.wait_until(function() return done end, 4000, fn .. " " .. value)
        T.assert_eq(err_out, "")
        T.assert_eq(n, expect_len)
    end
    -- LPUSH a, LPUSH b → [b, a]；RPUSH c → [b, a, c]
    push("AsyncLPush", "a", 1)
    push("AsyncLPush", "b", 2)
    push("AsyncRPush", "c", 3)

    local done, got_err, len = false, nil, nil
    redis.AsyncLLen(key, function(err, v)
        done, got_err, len = true, err, v
    end)
    T.wait_until(function() return done end, 4000, "LLen")
    T.assert_eq(got_err, "")
    T.assert_eq(len, 3)

    local pop_val
    done, got_err, pop_val = false, nil, nil
    redis.AsyncLPop(key, function(err, v)
        done, got_err, pop_val = true, err, v
    end)
    T.wait_until(function() return done end, 4000, "LPop")
    T.assert_eq(got_err, "")
    T.assert_eq(pop_val, "b")

    done, got_err, pop_val = false, nil, nil
    redis.AsyncRPop(key, function(err, v)
        done, got_err, pop_val = true, err, v
    end)
    T.wait_until(function() return done end, 4000, "RPop")
    T.assert_eq(got_err, "")
    T.assert_eq(pop_val, "c")

    del_key(key)
end, { timeout_ms = 15000 })

-- ── 7. Sorted Set ──────────────────────────────────────────────────
T.test("zset operations", function()
    ensure_redis()
    local key = env.key("zset")
    del_key(key)

    local function zadd(score, member)
        local done, err_out, n = false, nil, nil
        redis.AsyncZAdd(key, score, member, function(err, v)
            done, err_out, n = true, err, v
        end)
        T.wait_until(function() return done end, 4000, "ZAdd " .. member)
        T.assert_eq(err_out, "")
        T.assert_eq(n, 1)
    end
    zadd(10.0, "m_a")
    zadd(20.0, "m_b")
    zadd(30.0, "m_c")

    local done, got_err, members = false, nil, nil
    redis.AsyncZRange(key, 0, -1, false, function(err, v)
        done, got_err, members = true, err, v
    end)
    T.wait_until(function() return done end, 4000, "ZRange")
    T.assert_eq(got_err, "")
    T.assert_eq(members, { "m_a", "m_b", "m_c" })

    -- with_scores=true 返回扁平 [member, score, ...]
    done, got_err, members = false, nil, nil
    redis.AsyncZRange(key, 0, -1, true, function(err, v)
        done, got_err, members = true, err, v
    end)
    T.wait_until(function() return done end, 4000, "ZRange with scores")
    T.assert_eq(got_err, "")
    T.assert_eq(#members, 6)

    local score
    done, got_err, score = false, nil, nil
    redis.AsyncZScore(key, "m_b", function(err, v)
        done, got_err, score = true, err, v
    end)
    T.wait_until(function() return done end, 4000, "ZScore")
    T.assert_eq(got_err, "")
    T.assert_near(score, 20.0, 1e-9)

    local rank
    done, got_err, rank = false, nil, nil
    redis.AsyncZRank(key, "m_b", function(err, v)
        done, got_err, rank = true, err, v
    end)
    T.wait_until(function() return done end, 4000, "ZRank")
    T.assert_eq(got_err, "")
    T.assert_eq(rank, 1)

    local revrank
    done, got_err, revrank = false, nil, nil
    redis.AsyncZRevRank(key, "m_b", function(err, v)
        done, got_err, revrank = true, err, v
    end)
    T.wait_until(function() return done end, 4000, "ZRevRank")
    T.assert_eq(got_err, "")
    T.assert_eq(revrank, 1)

    local count
    done, got_err, count = false, nil, nil
    redis.AsyncZCount(key, 15.0, 25.0, function(err, v)
        done, got_err, count = true, err, v
    end)
    T.wait_until(function() return done end, 4000, "ZCount")
    T.assert_eq(got_err, "")
    T.assert_eq(count, 1)

    local new_score
    done, got_err, new_score = false, nil, nil
    redis.AsyncZIncrBy(key, "m_a", 5.0, function(err, v)
        done, got_err, new_score = true, err, v
    end)
    T.wait_until(function() return done end, 4000, "ZIncrBy")
    T.assert_eq(got_err, "")
    T.assert_near(new_score, 15.0, 1e-9)

    -- ZRangeWithScores → { {member=..., score=...}, ... }
    local pairs
    done, got_err, pairs = false, nil, nil
    redis.AsyncZRangeWithScores(key, 0, -1, function(err, v)
        done, got_err, pairs = true, err, v
    end)
    T.wait_until(function() return done end, 4000, "ZRangeWithScores")
    T.assert_eq(got_err, "")
    T.assert_type(pairs, "table")
    T.assert_eq(#pairs, 3)
    T.assert_eq(pairs[1].member, "m_a")
    T.assert_near(pairs[1].score, 15.0, 1e-9)

    -- ZRem 移除单个成员
    local removed
    done, got_err, removed = false, nil, nil
    redis.AsyncZRem(key, "m_c", function(err, v)
        done, got_err, removed = true, err, v
    end)
    T.wait_until(function() return done end, 4000, "ZRem")
    T.assert_eq(got_err, "")
    T.assert_eq(removed, 1)

    -- ZCard 剩余 2
    local card
    done, got_err, card = false, nil, nil
    redis.AsyncZCard(key, function(err, v)
        done, got_err, card = true, err, v
    end)
    T.wait_until(function() return done end, 4000, "ZCard")
    T.assert_eq(got_err, "")
    T.assert_eq(card, 2)

    -- ZRemRangeByRank 删除排名 [0,0] → 只剩 m_b
    local rmcnt
    done, got_err, rmcnt = false, nil, nil
    redis.AsyncZRemRangeByRank(key, 0, 0, function(err, v)
        done, got_err, rmcnt = true, err, v
    end)
    T.wait_until(function() return done end, 4000, "ZRemRangeByRank")
    T.assert_eq(got_err, "")
    T.assert_eq(rmcnt, 1)

    done, got_err, card = false, nil, nil
    redis.AsyncZCard(key, function(err, v)
        done, got_err, card = true, err, v
    end)
    T.wait_until(function() return done end, 4000, "ZCard2")
    T.assert_eq(got_err, "")
    T.assert_eq(card, 1)

    del_key(key)
end, { timeout_ms = 20000 })

-- ── 8. AsyncCall（泛型命令） ────────────────────────────────────────
T.test("generic AsyncCall", function()
    ensure_redis()
    local key = env.key("call")
    del_key(key)

    local done, got_err, res = false, nil, nil
    redis.AsyncCall("SET", key, "call_value", function(err, v)
        done, got_err, res = true, err, v
    end)
    T.wait_until(function() return done end, 4000, "AsyncCall SET")
    T.assert_eq(got_err, "")

    done, got_err, res = false, nil, nil
    redis.AsyncCall("GET", key, function(err, v)
        done, got_err, res = true, err, v
    end)
    T.wait_until(function() return done end, 4000, "AsyncCall GET")
    T.assert_eq(got_err, "")
    T.assert_eq(res, "call_value")

    -- 错误命令 → 返回非空 err
    done, got_err, res = false, nil, nil
    redis.AsyncCall("INCR", key, function(err, v)
        done, got_err, res = true, err, v
    end)
    T.wait_until(function() return done end, 4000, "AsyncCall INCR bad")
    T.assert_ne(got_err, "", "INCR on string key via AsyncCall must error")

    del_key(key)
end, { timeout_ms = 10000 })

-- ── 9. AsyncEval（服务端 Lua） ──────────────────────────────────────
T.test("generic AsyncEval", function()
    ensure_redis()

    local done, got_err, res = false, nil, nil
    redis.AsyncEval("return {KEYS[1], ARGV[1], ARGV[2]}", { "k1" }, { "a1", "a2" },
        function(err, v)
            done, got_err, res = true, err, v
        end)
    T.wait_until(function() return done end, 4000, "AsyncEval")
    T.assert_eq(got_err, "")
    T.assert_eq(res, { "k1", "a1", "a2" })

    -- 数值型返回值
    done, got_err, res = false, nil, nil
    redis.AsyncEval("return tonumber(ARGV[1]) + tonumber(ARGV[2])", {}, { "2", "3" },
        function(err, v)
            done, got_err, res = true, err, v
        end)
    T.wait_until(function() return done end, 4000, "AsyncEval numeric")
    T.assert_eq(got_err, "")
    T.assert_eq(res, 5)
end, { timeout_ms = 10000 })

-- ── 10. Await 协程风格 ──────────────────────────────────────────────
T.test("await coroutine style", function()
    ensure_redis()
    local key = env.key("await")
    local err = redis.Await("Del", key)
    T.assert_eq(err, "")

    local err2 = redis.Await("Set", key, "await_value")
    T.assert_eq(err2, "")

    local err3, got = redis.Await("Get", key)
    T.assert_eq(err3, "")
    T.assert_eq(got, "await_value")

    local err4, exists = redis.Await("Exists", key)
    T.assert_eq(err4, "")
    T.assert_true(exists)

    local err5, deleted = redis.Await("Del", key)
    T.assert_eq(err5, "")
    T.assert_eq(deleted, 1)

    -- INCR 走 Await，结果应为 1
    local err6, n = redis.Await("Incr", key)
    T.assert_eq(err6, "")
    T.assert_eq(n, 1)
    T.assert_eq(redis.Await("Del", key), "")

    -- Await 错误传播：对字符串值 INCR 返回错误串
    T.assert_eq(redis.Await("Set", key, "abc"), "")
    local bad_err, bad_val = redis.Await("Incr", key)
    T.assert_ne(bad_err, "", "Await should surface Redis error")
    T.assert_eq(bad_val, 0)
    T.assert_eq(redis.Await("Del", key), "")

    -- Sync 语法糖（等价 Await，协程内同步写法）
    T.assert_eq(redis.SyncSet(key, "sync_value"), "")
    local serr, sgot = redis.SyncGet(key)
    T.assert_eq(serr, "")
    T.assert_eq(sgot, "sync_value")
    local serr2, sniffed = redis.SyncIncrBy(key, 7)
    T.assert_ne(serr2, "", "SyncIncrBy on string value should surface error")
    T.assert_eq(sniffed, 0)
    T.assert_eq(redis.SyncDel(key), "")
end, { timeout_ms = 15000 })
