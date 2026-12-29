-- ============================================================================
-- tests/lua/integration/pg_test.lua
--
-- PostgreSQL Lua 绑定集成测试（依赖外部 PG，由 .env / GB_TEST_* 提供:5432）。
-- 覆盖：AsyncConnect、AsyncQuery、AsyncExecute（DDL/DML/参数化）、
--       事务 Begin/Commit/Rollback、类型映射、Await 协程风格。
--
-- 约定：回调 signature callback(err, ...)，err == "" 表示成功。
-- 所有用例幂等：建表用 IF NOT EXISTS，写入前清理行，执行后清理数据。
-- ============================================================================

local T   = luatest
local env = dofile(_gb_lua_root .. "/lib/env.lua")

local TABLE_MAIN  = "gb_lua_test_pg"
local TABLE_TYPES = "gb_lua_test_pg_types"

local function ensure_pg()
    if pg.IsConnected() then
        return
    end
    local done, ok, err_out = false, false, nil
    pg.AsyncConnect(env.pg, function(err, res)
        done, ok, err_out = true, res, err
    end)
    T.wait_until(function() return done end, 8000, "pg AsyncConnect")
    T.assert_eq(err_out, "", "pg connect failed")
    T.assert_true(ok, "pg connect ok flag")
end

-- 简化回调调用：exec(sql, params..., ) → err, affected
local function pg_exec(sql, ...)
    local params = { ... }
    local done, out_err, out_n = false, nil, nil
    params[#params + 1] = function(err, n)
        done, out_err, out_n = true, err, n
    end
    pg.AsyncExecute(sql, table.unpack(params))
    T.wait_until(function() return done end, 6000, "AsyncExecute: " .. sql)
    return out_err, out_n
end

local function pg_query(sql, ...)
    local params = { ... }
    local done, out_err, out_rows = false, nil, nil
    params[#params + 1] = function(err, rows)
        done, out_err, out_rows = true, err, rows
    end
    pg.AsyncQuery(sql, table.unpack(params))
    T.wait_until(function() return done end, 6000, "AsyncQuery: " .. sql)
    return out_err, out_rows
end

local function ensure_main_table()
    local err = pg_exec([[CREATE TABLE IF NOT EXISTS ]] .. TABLE_MAIN .. [[ (
        id    SERIAL PRIMARY KEY,
        name  TEXT NOT NULL,
        score INTEGER DEFAULT 0
    )]])
    T.assert_eq(err, "", "CREATE TABLE failed")
end

-- ── 1. Connect + SELECT 1 ──────────────────────────────────────────
T.test("connect and select 1", function()
    ensure_pg()
    T.assert_true(pg.IsConnected(), "pg.IsConnected() should be true")

    local err, rows = pg_query("SELECT 1 AS num")
    T.assert_eq(err, "")
    T.assert_type(rows, "table")
    T.assert_eq(#rows, 1)
    T.assert_eq(rows[1].num, 1)
end, { timeout_ms = 12000 })

-- ── 1b. 命名连接（与 db_server 的多 database 模型对齐） ──────────────
-- 旧式 pg.AsyncConnect(cfg, cb) 落到 "default"，其余 Async* 签名不变；
-- pg.Use(db) 可把默认连接切到 AsyncConnect(db, cfg, cb) 建立的命名连接。
T.test("named connections via pg.Use / pg.Databases", function()
    ensure_pg()
    local names = pg.Databases()
    T.assert_type(names, "table")
    T.assert_true(#names >= 1, "at least the default connection")
    T.assert_true(pg.Use("default"), "default connection should be selectable")
    T.assert_true(pg.IsConnected(), "default connection still usable")
    T.assert_false(pg.Use("no_such_database"), "unknown db must be rejected")
    local err, rows = pg_query("SELECT 1 AS num")
    T.assert_eq(err, "")
    T.assert_eq(rows[1].num, 1)
end, { timeout_ms = 12000 })

-- ── 2. DDL + 参数化 INSERT / SELECT（异步回调风格） ─────────────────
T.test("execute and parameterized query", function()
    ensure_pg()
    ensure_main_table()

    local err = pg_exec("DELETE FROM " .. TABLE_MAIN)
    T.assert_eq(err, "")

    -- 参数化 INSERT：4 个占位符 → 影响 2 行
    local err2, n = pg_exec(
        "INSERT INTO " .. TABLE_MAIN .. " (name, score) VALUES ($1, $2), ($3, $4)",
        "alice", 100, "bob", 200)
    T.assert_eq(err2, "")
    T.assert_eq(n, 2)

    local err3, rows = pg_query(
        "SELECT name, score FROM " .. TABLE_MAIN .. " WHERE score > $1 ORDER BY score", 150)
    T.assert_eq(err3, "")
    T.assert_type(rows, "table")
    T.assert_eq(#rows, 1)
    T.assert_eq(rows[1].name, "bob")
    T.assert_eq(rows[1].score, 200)

    -- NULL 参数：显式调用（nil 不能放进 helper 的 {...} 参数表，会截断长度）
    local done_null, err4, n2 = false, nil, nil
    pg.AsyncExecute(
        "INSERT INTO " .. TABLE_MAIN .. " (name, score) VALUES ($1, $2)",
        "carol", nil,
        function(err, n)
            done_null, err4, n2 = true, err, n
        end)
    T.wait_until(function() return done_null end, 6000, "insert NULL")
    T.assert_eq(err4, "")
    T.assert_eq(n2, 1)
    local err5, rows2 = pg_query(
        "SELECT score FROM " .. TABLE_MAIN .. " WHERE name = $1", "carol")
    T.assert_eq(err5, "")
    T.assert_eq(#rows2, 1)
    T.assert_nil(rows2[1].score)

    -- 错误 SQL 应返回非空错误串而不是崩溃
    local err6 = pg_exec("SELECT * FROM gb_table_that_does_not_exist")
    T.assert_ne(err6, "", "invalid SQL must return error string")

    local err7 = pg_exec("DELETE FROM " .. TABLE_MAIN)
    T.assert_eq(err7, "")
end, { timeout_ms = 20000 })

-- ── 3. 事务提交 ────────────────────────────────────────────────────
T.test("transaction commit", function()
    ensure_pg()
    ensure_main_table()
    T.assert_eq(pg_exec("DELETE FROM " .. TABLE_MAIN .. " WHERE name = $1", "tx_commit"), "")

    -- Begin
    local done, err, ok = false, nil, nil
    pg.AsyncBegin(function(e, o)
        done, err, ok = true, e, o
    end)
    T.wait_until(function() return done end, 5000, "AsyncBegin")
    T.assert_eq(err, "")
    T.assert_true(ok)

    T.assert_eq(pg_exec("INSERT INTO " .. TABLE_MAIN .. " (name, score) VALUES ($1, $2)",
                        "tx_commit", 321), "")

    done, err, ok = false, nil, nil
    pg.AsyncCommit(function(e, o)
        done, err, ok = true, e, o
    end)
    T.wait_until(function() return done end, 5000, "AsyncCommit")
    T.assert_eq(err, "")
    T.assert_true(ok)

    -- Commit 后独立查询可见
    local err2, rows = pg_query(
        "SELECT score FROM " .. TABLE_MAIN .. " WHERE name = $1", "tx_commit")
    T.assert_eq(err2, "")
    T.assert_eq(#rows, 1)
    T.assert_eq(rows[1].score, 321)

    T.assert_eq(pg_exec("DELETE FROM " .. TABLE_MAIN .. " WHERE name = $1", "tx_commit"), "")
end, { timeout_ms = 20000 })

-- ── 4. 事务回滚 ────────────────────────────────────────────────────
T.test("transaction rollback", function()
    ensure_pg()
    ensure_main_table()
    T.assert_eq(pg_exec("DELETE FROM " .. TABLE_MAIN .. " WHERE name = $1", "tx_rollback"), "")

    local done, err, ok = false, nil, nil
    pg.AsyncBegin(function(e, o)
        done, err, ok = true, e, o
    end)
    T.wait_until(function() return done end, 5000, "AsyncBegin")
    T.assert_eq(err, "")
    T.assert_true(ok)

    T.assert_eq(pg_exec("INSERT INTO " .. TABLE_MAIN .. " (name, score) VALUES ($1, $2)",
                        "tx_rollback", 777), "")

    done, err, ok = false, nil, nil
    pg.AsyncRollback(function(e, o)
        done, err, ok = true, e, o
    end)
    T.wait_until(function() return done end, 5000, "AsyncRollback")
    T.assert_eq(err, "")
    T.assert_true(ok)

    local err2, rows = pg_query(
        "SELECT score FROM " .. TABLE_MAIN .. " WHERE name = $1", "tx_rollback")
    T.assert_eq(err2, "")
    T.assert_eq(#rows, 0, "rolled back row must not exist")
end, { timeout_ms = 20000 })

-- ── 5. 类型映射（REAL / DOUBLE / TIMESTAMP / NULL） ────────────────
T.test("type mapping", function()
    ensure_pg()
    local err = pg_exec([[CREATE TABLE IF NOT EXISTS ]] .. TABLE_TYPES .. [[ (
        id       SERIAL PRIMARY KEY,
        f4       REAL,
        f8       DOUBLE PRECISION,
        ts       TIMESTAMP,
        note     TEXT,
        nullable TEXT
    )]])
    T.assert_eq(err, "")
    T.assert_eq(pg_exec("DELETE FROM " .. TABLE_TYPES), "")

    local done_ins, err2, n = false, nil, nil
    pg.AsyncExecute(
        "INSERT INTO " .. TABLE_TYPES .. " (f4, f8, ts, note, nullable) VALUES ($1, $2, $3, $4, $5)",
        1.5, 2.25, "2024-01-02 03:04:05", "abc", nil,
        function(err, affected)
            done_ins, err2, n = true, err, affected
        end)
    T.wait_until(function() return done_ins end, 6000, "insert types")
    T.assert_eq(err2, "")
    T.assert_eq(n, 1)

    local err3, rows = pg_query(
        "SELECT f4, f8, ts, note, nullable FROM " .. TABLE_TYPES)
    T.assert_eq(err3, "")
    T.assert_eq(#rows, 1)
    local r = rows[1]
    T.assert_near(r.f4, 1.5, 1e-4, "REAL mapping")
    T.assert_near(r.f8, 2.25, 1e-9, "DOUBLE mapping")
    T.assert_type(r.ts, "string", "TIMESTAMP mapping")
    T.assert_contains(r.ts, "2024-01-02")
    T.assert_eq(r.note, "abc")
    T.assert_nil(r.nullable, "NULL mapping")

    T.assert_eq(pg_exec("DELETE FROM " .. TABLE_TYPES), "")
end, { timeout_ms = 20000 })

-- ── 6. Await 协程风格 ──────────────────────────────────────────────
T.test("await coroutine style", function()
    ensure_pg()
    ensure_main_table()
    T.assert_eq(pg.Await("Execute", "DELETE FROM " .. TABLE_MAIN .. " WHERE name = $1", "await_pg"), "")

    local err = pg.Await("Execute",
        "INSERT INTO " .. TABLE_MAIN .. " (name, score) VALUES ($1, $2)",
        "await_pg", 555)
    T.assert_eq(err, "")

    local err2, rows = pg.Await("Query",
        "SELECT score FROM " .. TABLE_MAIN .. " WHERE name = $1", "await_pg")
    T.assert_eq(err2, "")
    T.assert_eq(#rows, 1)
    T.assert_eq(rows[1].score, 555)

    -- Await 事务：Begin → 修改 → Rollback → 数据不可见
    local errb, okb = pg.Await("Begin")
    T.assert_eq(errb, "")
    T.assert_true(okb)
    T.assert_eq(pg.Await("Execute",
        "UPDATE " .. TABLE_MAIN .. " SET score = $1 WHERE name = $2", 999, "await_pg"), "")
    local errr, okr = pg.Await("Rollback")
    T.assert_eq(errr, "")
    T.assert_true(okr)

    local err3, rows2 = pg.Await("Query",
        "SELECT score FROM " .. TABLE_MAIN .. " WHERE name = $1", "await_pg")
    T.assert_eq(err3, "")
    T.assert_eq(rows2[1].score, 555, "rollback should revert update")

    T.assert_eq(pg.Await("Execute", "DELETE FROM " .. TABLE_MAIN .. " WHERE name = $1", "await_pg"), "")

    -- Sync 语法糖（等价 Await，协程内同步写法）
    T.assert_eq(pg.SyncExecute("DELETE FROM " .. TABLE_MAIN .. " WHERE name = $1", "sync_pg"), "")
    local serr, sn = pg.SyncExecute(
        "INSERT INTO " .. TABLE_MAIN .. " (name, score) VALUES ($1, $2)",
        "sync_pg", 777)
    T.assert_eq(serr, "")
    T.assert_eq(sn, 1)
    local sqerr, srows = pg.SyncQuery(
        "SELECT score FROM " .. TABLE_MAIN .. " WHERE name = $1", "sync_pg")
    T.assert_eq(sqerr, "")
    T.assert_eq(#srows, 1)
    T.assert_eq(srows[1].score, 777)
    T.assert_eq(pg.SyncExecute("DELETE FROM " .. TABLE_MAIN .. " WHERE name = $1", "sync_pg"), "")
end, { timeout_ms = 20000 })

-- ── 7. 断线自动重连 ────────────────────────────────────────────────
T.test("auto reconnect after backend terminated", function()
    ensure_pg()
    ensure_main_table()

    -- 终止当前后端连接（仅影响本测试进程自己的连接）
    local done, err = false, nil
    pg.AsyncQuery("SELECT pg_terminate_backend(pg_backend_pid())", function(e)
        done, err = true, e
    end)
    T.wait_until(function() return done end, 6000, "terminate own backend")

    -- 探测一次，确保断线被感知（服务端终止可能在本条查询返回后才断开）
    local saw_down = false
    local function probe(label, timeout_ms)
        local d, e = false, nil
        pg.AsyncQuery("SELECT 1 AS ok", function(pe)
            d, e = true, pe
        end)
        T.wait_until(function() return d end, timeout_ms, label)
        if e ~= "" or not pg.IsConnected() then
            saw_down = true
        end
        return e
    end

    if not saw_down then
        probe("probe after terminate", 6000)
    end

    -- 等待连接级自动重连恢复
    T.wait_until(function() return pg.IsConnected() end, 12000, "pg auto reconnect")
    T.assert_true(saw_down, "connection loss should have been detected")

    local err3, rows = pg_query("SELECT 1 AS ok")
    T.assert_eq(err3, "", "reconnect query should succeed")
    T.assert_eq(#rows, 1)
    T.assert_eq(rows[1].ok, 1)
end, { timeout_ms = 30000 })
