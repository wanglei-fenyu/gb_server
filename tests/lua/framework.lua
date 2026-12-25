-- ============================================================================
-- tests/lua/framework.lua — 极简 Lua 测试框架（无外部依赖）
--
-- 由 C++ 驱动（tests/lua/lua_runner.cpp）加载并驱动：
--   1. 测试脚本在文件顶层调用 luatest.test(name, fn, opts) 注册用例；
--   2. C++ 逐个用例把 fn 放进 coroutine 执行；
--   3. 同步用例一次跑完；异步用例有两种写法：
--        a) 回调风格：发起异步调用后调用 luatest.wait_until(pred, ms, label)
--           轮询等待条件成立（C++ 侧持续 pump Worker::ProcessFrame 驱动回调）；
--        b) 协程风格：直接调用 redis.Await / pg.Await / nats.Await / etcd.Await，
--           它们会 coroutine.yield() 等待回调 resume，本框架不会抢占恢复。
--   4. 用例抛错/断言失败/超时都会记为 failed，不影响后续用例。
--
-- 断言（失败时抛错并带调用位置）：
--   luatest.assert_true(v, msg)       真值
--   luatest.assert_false(v, msg)      假值
--   luatest.assert_eq(a, b, msg)      深比较（表按结构比较）
--   luatest.assert_ne(a, b, msg)
--   luatest.assert_nil(v, msg)
--   luatest.assert_not_nil(v, msg)
--   luatest.assert_type(v, typename, msg)
--   luatest.assert_near(a, b, eps, msg)
--   luatest.assert_contains(s, sub, msg)
--   luatest.assert_match(s, pattern, msg)
--   luatest.assert_error(fn, pattern, msg)
-- ============================================================================

luatest = {}

local M = luatest
M.tests = {}
M._suite = nil
M._current = nil
M._poll = false

-- ── 时间源（C++ 注入，单调毫秒）──────────────────────────────────────────
local function now_ms()
    return _gb_test_now_ms()
end

-- ── 注册 ──────────────────────────────────────────────────────────────────
local function full_name(name)
    if M._suite and M._suite ~= "" then
        return M._suite .. " / " .. name
    end
    return name
end

--- 清空已注册用例（C++ 每加载一个新文件前调用）。
function M.reset()
    M.tests = {}
    M._suite = nil
    M._current = nil
    M._poll = false
end

--- 用例分组：describe("组名", function() ... end)
function M.describe(name, fn)
    local prev = M._suite
    M._suite = full_name(name)
    local ok, err = pcall(fn)
    M._suite = prev
    if not ok then
        error("describe '" .. tostring(name) .. "' registration failed: " .. tostring(err), 0)
    end
end

--- 注册一个用例。opts 支持 { timeout_ms = 5000 }。
function M.test(name, fn, opts)
    if type(name) ~= "string" or name == "" then
        error("luatest.test: name must be a non-empty string", 2)
    end
    if type(fn) ~= "function" then
        error("luatest.test: fn must be a function for test '" .. name .. "'", 2)
    end
    M.tests[#M.tests + 1] = {
        name       = full_name(name),
        fn         = fn,
        timeout_ms = opts and opts.timeout_ms or nil,
    }
end

-- ── 值的可读表示（失败信息用）────────────────────────────────────────────
local function fmt(v, depth)
    depth = depth or 0
    local t = type(v)
    if t == "string" then
        local s = v
        if #s > 120 then
            s = s:sub(1, 80) .. "...<" .. #v .. " bytes>"
        end
        return string.format("%q", s)
    elseif t == "number" then
        if v ~= v then return "nan" end
        if v == math.huge then return "inf" end
        if v == -math.huge then return "-inf" end
        return tostring(v)
    elseif t == "table" then
        if depth >= 2 then return "{...}" end
        local parts = {}
        local n = 0
        for k, val in pairs(v) do
            n = n + 1
            if n > 8 then
                parts[#parts + 1] = "..."
                break
            end
            parts[#parts + 1] = "[" .. fmt(k, depth + 1) .. "]=" .. fmt(val, depth + 1)
        end
        return "{" .. table.concat(parts, ", ") .. "}"
    end
    return tostring(v)
end
M.fmt = fmt

-- ── 深度比较 ──────────────────────────────────────────────────────────────
local function deep_equal(a, b, seen)
    if a == b then
        return true
    end
    if type(a) ~= type(b) then
        return false
    end
    if type(a) == "number" then
        -- NaN 视作相等，避免测试里比较 NaN 时产生困惑
        return a ~= a and b ~= b
    end
    if type(a) ~= "table" then
        return false
    end
    seen = seen or {}
    if seen[a] ~= nil then
        return seen[a] == b
    end
    seen[a] = b
    for k, v in pairs(a) do
        if not deep_equal(v, b[k], seen) then
            return false
        end
    end
    for k in pairs(b) do
        if a[k] == nil then
            return false
        end
    end
    return true
end
M.deep_equal = deep_equal

local function fail(msg, level)
    error(msg, (level or 1) + 1)
end

local function fail_with_detail(msg, detail)
    if detail and detail ~= "" then
        error((msg or "assertion failed") .. " -- " .. tostring(detail), 3)
    end
    error(msg or "assertion failed", 3)
end

-- ── 断言 ──────────────────────────────────────────────────────────────────
function M.assert_true(v, msg)
    if not v then
        fail_with_detail(msg or "expected truthy value", "got " .. fmt(v))
    end
end

function M.assert_false(v, msg)
    if v then
        fail_with_detail(msg or "expected falsy value", "got " .. fmt(v))
    end
end

function M.assert_eq(a, e, msg)
    if not deep_equal(a, e) then
        fail_with_detail(msg or "values are not equal",
                         "expected " .. fmt(e) .. ", got " .. fmt(a))
    end
end

function M.assert_ne(a, b, msg)
    if deep_equal(a, b) then
        fail_with_detail(msg or "values should differ", "both are " .. fmt(a))
    end
end

function M.assert_nil(v, msg)
    if v ~= nil then
        fail_with_detail(msg or "expected nil", "got " .. fmt(v))
    end
end

function M.assert_not_nil(v, msg)
    if v == nil then
        fail(msg or "expected non-nil value")
    end
end

function M.assert_type(v, t, msg)
    if type(v) ~= t then
        fail_with_detail(msg or ("expected type " .. tostring(t)),
                         "got type " .. type(v) .. " (" .. fmt(v) .. ")")
    end
end

function M.assert_near(a, b, eps, msg)
    eps = eps or 1e-9
    if type(a) ~= "number" or type(b) ~= "number" or math.abs(a - b) > eps then
        fail_with_detail(msg or "numbers are not near",
                         "expected " .. tostring(b) .. " ± " .. tostring(eps)
                         .. ", got " .. tostring(a))
    end
end

function M.assert_contains(s, sub, msg)
    if type(s) ~= "string" then
        fail_with_detail(msg or "expected a string to contain substring",
                         "got type " .. type(s))
    end
    if not string.find(s, sub, 1, true) then
        fail_with_detail(msg or "substring not found",
                         fmt(sub) .. " not in " .. fmt(s))
    end
end

function M.assert_match(s, pattern, msg)
    if type(s) ~= "string" then
        fail_with_detail(msg or "expected a string to match pattern",
                         "got type " .. type(s))
    end
    if not string.find(s, pattern) then
        fail_with_detail(msg or "pattern not matched",
                         fmt(pattern) .. " vs " .. fmt(s))
    end
end

--- 断言 fn 抛错（可选 pattern 匹配错误文本），返回错误文本。
function M.assert_error(fn, pattern, msg)
    local ok, err = pcall(fn)
    if ok then
        fail(msg or "expected function to raise an error")
    end
    local text = tostring(err)
    if pattern and not string.find(text, pattern, 1, true) then
        fail_with_detail(msg or "error message does not contain pattern",
                         fmt(pattern) .. " not in " .. fmt(text))
    end
    return text
end

-- ── 异步等待（回调风格；只能在用例函数内调用）────────────────────────────
--- 轮询 pred 直到返回真值或超时。
function M.wait_until(pred, timeout_ms, label)
    timeout_ms = timeout_ms or 5000
    local deadline = now_ms() + timeout_ms
    while true do
        local ok, res = pcall(pred)
        if not ok then
            error("wait_until predicate error: " .. tostring(res), 2)
        end
        if res then
            return true
        end
        if now_ms() >= deadline then
            error("wait_until timeout (" .. tostring(timeout_ms) .. " ms): "
                  .. tostring(label or "condition not met"), 2)
        end
        -- 通知 C++ 驱动：本协程在轮询等待，可定时恢复检查条件
        M._poll = true
        coroutine.yield()
        M._poll = false
    end
end

M.wait = M.wait_until

--- 等待 ms 毫秒（期间继续 pump 帧循环，定时器/回调会正常触发）。
function M.sleep(ms)
    local deadline = now_ms() + ms
    while now_ms() < deadline do
        M._poll = true
        coroutine.yield()
        M._poll = false
    end
end

-- ── 驱动接口（由 C++ 调用；测试脚本请勿直接调用）──────────────────────────
local function status_string(cur)
    if cur.finished or coroutine.status(cur.co) == "dead" then
        if not cur.ok and not cur.err then
            cur.err = "unknown error"
        end
        return cur.ok and "passed" or "failed"
    end
    return "waiting"
end

function M._begin(index)
    local test = M.tests[index]
    if not test then
        return "failed"
    end
    local cur = { test = test, ok = false, err = nil, finished = false }
    M._current = cur
    M._poll = false

    local co = coroutine.create(function()
        local ok, err = xpcall(test.fn, debug.traceback)
        if ok then
            cur.ok = true
        else
            cur.ok = false
            cur.err = tostring(err)
        end
        cur.finished = true
    end)
    cur.co = co

    local ok, err = coroutine.resume(co)
    if not ok then
        cur.ok = false
        cur.err = tostring(err)
        cur.finished = true
    end
    return status_string(cur)
end

function M._step()
    local cur = M._current
    if not cur then
        return "failed"
    end
    if cur.finished or coroutine.status(cur.co) == "dead" then
        cur.finished = true
        return status_string(cur)
    end
    -- 仅当协程停在 wait_until/sleep 的 yield 上时才由驱动恢复；
    -- 停在 redis.Await/pg.Await 等外部 resume 上时保持等待，避免抢占恢复。
    if M._poll and coroutine.status(cur.co) == "suspended" then
        local ok, err = coroutine.resume(cur.co)
        if not ok then
            cur.ok = false
            cur.err = tostring(err)
            cur.finished = true
        end
    end
    return status_string(cur)
end

function M._abort(reason)
    local cur = M._current
    if cur and not cur.finished then
        cur.ok = false
        cur.err = tostring(reason or "aborted")
        cur.finished = true
    end
end

function M._last_error()
    local cur = M._current
    if cur and cur.err then
        return tostring(cur.err)
    end
    return ""
end

return M
