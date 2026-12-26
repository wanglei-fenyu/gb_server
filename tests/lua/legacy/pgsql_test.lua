-- =====================================================================
-- unit_tests/pgsql_test.lua
--
-- PostgreSQL Lua 绑定测试（回调风格 + Await 协程风格）。
-- 历史遗留脚本：原由旧 test/ 目标以绝对路径加载，现保留作参考。
--
-- 约定：
--   pg_state 表汇报结果（.done / .ok / .msg）
--   错误约定：回调首参 err，"" 表示成功。
--   注意：pg.AsyncConnect 由第一个测试函数建立全局连接，后续复用。
-- =====================================================================

pg_state = { done = false, ok = false, msg = "" }

local function reset_pg()
    pg_state.done = false
    pg_state.ok   = false
    pg_state.msg  = ""
end

-- ── 1. AsyncConnect + AsyncQuery ───────────────────────────────────
function test_pg_connect()
    reset_pg()
    pg.AsyncConnect({
        host            = "127.0.0.1",
        port            = 5432,
        database        = "mydb",
        user            = "fys",
        password        = os.getenv("GB_PG_PASSWORD") or "",
        connect_timeout = 5
    }, function(err, ok)
        if err ~= "" then
            pg_state.msg  = "Connect error: " .. err
            pg_state.done = true
            return
        end
        if not ok then
            pg_state.msg  = "Connect returned false"
            pg_state.done = true
            return
        end

        pg.AsyncQuery("SELECT 1 AS num", function(err2, rows)
            pg_state.done = true
            if err2 ~= "" then
                pg_state.msg = "Query error: " .. err2
            elseif rows == nil or #rows == 0 then
                pg_state.msg = "Query returned 0 rows"
            else
                pg_state.ok  = true
                pg_state.msg = "ok"
            end
        end)
    end)
end

-- ── 2. AsyncExecute (DDL + DML) + AsyncQuery ──────────────────────
function test_pg_execute()
    reset_pg()

    pg.AsyncExecute([[CREATE TABLE IF NOT EXISTS unit_test_pg (
        id    SERIAL PRIMARY KEY,
        name  TEXT NOT NULL,
        score INTEGER DEFAULT 0
    )]], function(err, n)
        if err ~= "" then
            pg_state.msg  = "CREATE TABLE error: " .. err
            pg_state.done = true
            return
        end

        -- 清理历史数据：表跨运行持久化，重复运行会累积 alice/bob 行，
        -- 导致下方 "SELECT score > 150" 期望 1 行实际多行（幂等性修复）。
        pg.AsyncExecute("DELETE FROM unit_test_pg", function(err_clean, n_clean)
            if err_clean ~= "" then
                pg_state.msg  = "DELETE cleanup error: " .. err_clean
                pg_state.done = true
                return
            end

            pg.AsyncExecute("INSERT INTO unit_test_pg (name, score) VALUES ($1, $2), ($3, $4)",
                            "alice", 100, "bob", 200, function(err2, n2)
                if err2 ~= "" then
                    pg_state.msg  = "INSERT error: " .. err2
                    pg_state.done = true
                    return
                end
                if n2 ~= 2 then
                    pg_state.msg = "INSERT affected " .. tostring(n2) .. " rows (expected 2)"
                    pg_state.done = true
                    return
                end

                pg.AsyncQuery("SELECT name, score FROM unit_test_pg WHERE score > $1 ORDER BY score", 150,
                    function(err3, rows)
                        pg_state.done = true
                        if err3 ~= "" then
                            pg_state.msg = "Query error: " .. err3
                        elseif rows == nil or #rows ~= 1 then
                            pg_state.msg = "Query expected 1 row, got " .. tostring(rows and #rows or 0)
                        elseif rows[1].name ~= "bob" then
                            pg_state.msg = "Query row name mismatch: " .. tostring(rows[1].name)
                        else
                            pg_state.ok  = true
                            pg_state.msg = "ok"
                        end
                    end)
            end)
        end)
    end)
end

-- ── 3. 事务：AsyncBegin + AsyncCommit ─────────────────────────────
function test_pg_transaction()
    reset_pg()

    pg.AsyncExecute("DELETE FROM unit_test_pg WHERE name = $1", "tx_test", function(err)
        if err ~= "" then
            pg_state.msg  = "DELETE error: " .. err
            pg_state.done = true
            return
        end
        pg.AsyncBegin(function(err2, ok2)
            if err2 ~= "" or not ok2 then
                pg_state.msg  = "Begin error: " .. err2
                pg_state.done = true
                return
            end
            pg.AsyncExecute("INSERT INTO unit_test_pg (name, score) VALUES ($1, $2)",
                            "tx_test", 999, function(err3)
                if err3 ~= "" then
                    pg_state.msg  = "tx INSERT error: " .. err3
                    pg_state.done = true
                    return
                end
                pg.AsyncCommit(function(err4, ok4)
                    if err4 ~= "" or not ok4 then
                        pg_state.msg  = "Commit error: " .. err4
                        pg_state.done = true
                        return
                    end
                    pg.AsyncQuery("SELECT score FROM unit_test_pg WHERE name = $1", "tx_test",
                        function(err5, rows)
                            pg_state.done = true
                            if err5 ~= "" then
                                pg_state.msg = "tx verify Query error: " .. err5
                            elseif rows == nil or #rows ~= 1 or rows[1].score ~= 999 then
                                pg_state.msg = "committed row not found"
                            else
                                pg_state.ok  = true
                                pg_state.msg = "ok"
                            end
                        end)
                end)
            end)
        end)
    end)
end

-- ── 4. 事务回滚：AsyncBegin + AsyncRollback ───────────────────────
function test_pg_rollback()
    reset_pg()

    pg.AsyncExecute("DELETE FROM unit_test_pg WHERE name = $1", "rb_test", function(err)
        if err ~= "" then
            pg_state.msg  = "DELETE error: " .. err
            pg_state.done = true
            return
        end
        pg.AsyncBegin(function(err2, ok2)
            if err2 ~= "" or not ok2 then
                pg_state.msg  = "Begin error: " .. err2
                pg_state.done = true
                return
            end
            pg.AsyncExecute("INSERT INTO unit_test_pg (name, score) VALUES ($1, $2)",
                            "rb_test", 111, function(err3)
                if err3 ~= "" then
                    pg_state.msg  = "rb INSERT error: " .. err3
                    pg_state.done = true
                    return
                end
                pg.AsyncRollback(function(err4, ok4)
                    if err4 ~= "" or not ok4 then
                        pg_state.msg  = "Rollback error: " .. err4
                        pg_state.done = true
                        return
                    end
                    pg.AsyncQuery("SELECT score FROM unit_test_pg WHERE name = $1", "rb_test",
                        function(err5, rows)
                            pg_state.done = true
                            if err5 ~= "" then
                                pg_state.msg = "rb verify Query error: " .. err5
                            elseif rows ~= nil and #rows ~= 0 then
                                pg_state.msg = "rolled-back row still exists"
                            else
                                pg_state.ok  = true
                                pg_state.msg = "ok"
                            end
                        end)
                end)
            end)
        end)
    end)
end

-- ── 5. Await 协程风格 ─────────────────────────────────────────────
function test_pg_await()
    reset_pg()
    local co = coroutine.create(function()
        local err, ok = pg.Await("Connect", {
            host            = "127.0.0.1",
            port            = 5432,
            database        = "mydb",
            user            = "fys",
            password        = os.getenv("GB_PG_PASSWORD") or "",
            connect_timeout = 5
        })
        if err ~= "" or not ok then
            pg_state.msg  = "Await Connect error: " .. err
            pg_state.done = true
            return
        end

        local err2, rows = pg.Await("Query", "SELECT 1 AS num")
        if err2 ~= "" then
            pg_state.msg  = "Await Query error: " .. err2
            pg_state.done = true
            return
        end

        if rows == nil or #rows == 0 then
            pg_state.msg = "Await Query returned 0 rows"
        else
            pg_state.ok  = true
            pg_state.msg = "ok"
        end
        pg_state.done = true
    end)

    coroutine.resume(co)
end

-- ── 6. 类型映射：NULL + FLOAT/DOUBLE/TIMESTAMP ─────────────────────
function test_pg_types()
    reset_pg()

    pg.AsyncExecute([[CREATE TABLE IF NOT EXISTS unit_test_types_lua (
        id   SERIAL PRIMARY KEY,
        f4   REAL,
        f8   DOUBLE PRECISION,
        ts   TIMESTAMP,
        note TEXT,
        nullable TEXT
    )]], function(err)
        if err ~= "" then
            pg_state.msg  = "CREATE TABLE error: " .. err
            pg_state.done = true
            return
        end

        pg.AsyncExecute("DELETE FROM unit_test_types_lua", function(err_clean)
            if err_clean ~= "" then
                pg_state.msg  = "DELETE error: " .. err_clean
                pg_state.done = true
                return
            end

            -- Lua number 1.5/2.25 → DOUBLE 参数（PG 服务端按目标列转换）；
            -- ts 传字符串（STRING 参数，正常编码）；nil → NULL 参数（最后一位）。
            pg.AsyncExecute("INSERT INTO unit_test_types_lua (f4, f8, ts, note, nullable) VALUES ($1, $2, $3, $4, $5)",
                            1.5, 2.25, "2024-01-02 03:04:05", "abc", nil, function(err2, n2)
                if err2 ~= "" then
                    pg_state.msg  = "INSERT error: " .. err2
                    pg_state.done = true
                    return
                end
                if n2 ~= 1 then
                    pg_state.msg = "INSERT affected " .. tostring(n2) .. " rows (expected 1)"
                    pg_state.done = true
                    return
                end

                pg.AsyncQuery("SELECT f4, f8, ts, note, nullable FROM unit_test_types_lua",
                    function(err3, rows)
                        pg_state.done = true
                        if err3 ~= "" then
                            pg_state.msg = "Query error: " .. err3
                        elseif rows == nil or #rows ~= 1 then
                            pg_state.msg = "Query expected 1 row, got " .. tostring(rows and #rows or 0)
                        else
                            local r = rows[1]
                            if r.f4 ~= 1.5 then
                                pg_state.msg = "f4 (REAL) mismatch: " .. tostring(r.f4)
                            elseif r.f8 ~= 2.25 then
                                pg_state.msg = "f8 (DOUBLE) mismatch: " .. tostring(r.f8)
                            elseif type(r.ts) ~= "string" or not string.find(r.ts, "2024-01-02", 1, true) then
                                pg_state.msg = "ts (TIMESTAMP) mismatch: " .. tostring(r.ts)
                            elseif r.note ~= "abc" then
                                pg_state.msg = "note mismatch: " .. tostring(r.note)
                            elseif r.nullable ~= nil then
                                pg_state.msg = "nullable should be nil, got " .. tostring(r.nullable)
                            else
                                pg_state.ok  = true
                                pg_state.msg = "ok"
                            end
                        end
                    end)
            end)
        end)
    end)
end
