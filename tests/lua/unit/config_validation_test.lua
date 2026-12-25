-- ============================================================================
-- tests/lua/unit/config_validation_test.lua
--
-- 中间件配置校验单元测试（不依赖外部服务）：
--   - redis.Connect 对非法配置返回 false
--   - pg.AsyncConnect 对非法配置回调错误
-- ============================================================================

local T = luatest

T.test("redis.Connect rejects invalid config", function()
    T.assert_false(redis.Connect({ host = "" }), "empty host")
    T.assert_false(redis.Connect({ host = "127.0.0.1", port = 70000 }), "port out of range")
    T.assert_false(redis.Connect({ host = "127.0.0.1", port = 6379, pool_size = 0 }), "pool_size 0")
    T.assert_false(redis.Connect({ host = "127.0.0.1", port = 6379, db = 99 }), "db out of range")
    T.assert_false(redis.Connect({ host = "127.0.0.1", port = 6379, timeout = 10 }), "timeout too small")
    T.assert_false(redis.Connect({ host = 123 }), "host wrong type")
end, { timeout_ms = 5000 })

T.test("pg.AsyncConnect rejects invalid config", function()
    local cases = {
        { host = "" },
        { host = "127.0.0.1", port = 70000, user = "u", database = "d" },
        { host = "127.0.0.1", port = 5432, user = "", database = "d" },
        { host = "127.0.0.1", port = 5432, user = "u", database = "" },
        { host = "127.0.0.1", port = 5432, user = "u", database = "d", connect_timeout = 0 },
        { host = "127.0.0.1", port = 5432, user = "u", database = "d", use_ssl = "yes" },
    }
    for i, cfg in ipairs(cases) do
        local done, err, ok = false, nil, nil
        pg.AsyncConnect(cfg, function(e, o)
            done, err, ok = true, e, o
        end)
        T.wait_until(function() return done end, 2000, "pg invalid config case " .. i)
        T.assert_true(err ~= nil and err ~= "", "case " .. i .. " expected error message")
        T.assert_false(ok, "case " .. i .. " expected ok=false")
    end
end, { timeout_ms = 15000 })
