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

T.test("mongo API registered and rejects invalid config", function()
    local api = {
        "Connect", "IsConnected", "Use", "Database", "Db",
        "AsyncPing", "AsyncInsertOne", "AsyncInsertMany", "AsyncFindOne",
        "AsyncFind", "AsyncAggregate", "AsyncCount", "AsyncUpdateOne", "AsyncUpdateMany",
        "AsyncReplaceOne", "AsyncUpsert", "AsyncDeleteOne", "AsyncDeleteMany",
        "AsyncRunCommand", "AsyncCreateIndex", "AsyncCreateIndexes",
        "AsyncDropIndex", "AsyncListIndexes", "AsyncDropCollection",
        "AsyncBulkWrite", "AsyncFindOneAndUpdate", "AsyncFindOneAndReplace",
        "AsyncFindOneAndDelete", "Await",
        "SyncPing", "SyncInsertOne", "SyncInsertMany", "SyncFindOne",
        "SyncFind", "SyncAggregate", "SyncCount", "SyncUpdateOne", "SyncUpdateMany",
        "SyncReplaceOne", "SyncUpsert", "SyncDeleteOne", "SyncDeleteMany",
        "SyncRunCommand", "SyncCreateIndex", "SyncCreateIndexes",
        "SyncDropIndex", "SyncListIndexes", "SyncDropCollection",
        "SyncBulkWrite", "SyncFindOneAndUpdate", "SyncFindOneAndReplace",
        "SyncFindOneAndDelete",
    }
    for _, name in ipairs(api) do
        T.assert_eq(type(mongo[name]), "function", "mongo." .. name .. " should be function")
    end
    T.assert_false(mongo.IsConnected(), "unit suite must not hold a live Mongo connection")

    T.assert_false(mongo.Connect({ host = "" }), "empty host")
    T.assert_false(mongo.Connect({ host = 123 }), "host wrong type")
    T.assert_false(mongo.Connect({ host = "127.0.0.1", port = 70000 }), "port out of range")
    T.assert_false(mongo.Connect({ host = "127.0.0.1", port = 27017, pool_size = 0 }),
        "pool_size 0")
    T.assert_false(mongo.Connect({ host = "127.0.0.1", port = 27017, op_threads = 0 }),
        "op_threads 0")
    T.assert_false(mongo.Connect({ host = "127.0.0.1", port = 27017, queue_capacity = 0 }),
        "queue_capacity 0")
    T.assert_false(mongo.Connect({ host = "127.0.0.1", port = 27017, connect_timeout_ms = 10 }),
        "connect timeout too small")

    -- 未设置库时异步调用立即回调错误（配置里没有默认库，库名由业务用 Use/Db 定义）
    local done0, err0 = false, nil
    mongo.AsyncFindOne("c", {}, function(e, doc)
        done0, err0 = true, e
    end)
    T.wait_until(function() return done0 end, 2000, "mongo no db callback")
    T.assert_true(type(err0) == "string" and err0:find("database not set") ~= nil,
        "expected database not set error, got: " .. tostring(err0))

    -- 未建连时异步调用在发起 Worker 线程回调 NotInitialized（先 Use 设定当前库）
    local used, uerr = mongo.Use("gb_unit")
    T.assert_true(used, "mongo.Use valid db failed: " .. tostring(uerr))
    T.assert_eq(mongo.Database(), "gb_unit")

    local done, err = false, nil
    mongo.AsyncFindOne("c", {}, function(e, doc)
        done, err = true, e
    end)
    T.wait_until(function() return done end, 2000, "mongo uninitialized callback")
    T.assert_true(type(err) == "string" and err ~= "", "expected error for uninitialized mongo")

    -- 空集合名 / 非法入参在进入 op 线程前直接回调错误
    local done2, err2 = false, nil
    mongo.AsyncInsertOne("", { a = 1 }, function(e, ok)
        done2, err2 = true, e
    end)
    T.wait_until(function() return done2 end, 2000, "mongo empty collection callback")
    T.assert_true(type(err2) == "string" and err2 ~= "", "expected empty collection error")

    local done3, err3 = false, nil
    mongo.AsyncFindOne("c", { 1, 2, 3 }, function(e, doc)
        done3, err3 = true, e
    end)
    T.wait_until(function() return done3 end, 2000, "mongo invalid filter callback")
    T.assert_true(type(err3) == "string" and err3 ~= "", "expected invalid filter error")

    -- 批量写入参在客户端校验阶段直接拒绝（不进入 op 线程）
    local reject_cases = {
        { {}, "empty operations" },
        { { { op = "bogus", filter = {} } }, "unsupported op" },
        { { { op = "updateOne", update = { ["$set"] = { a = 1 } } } }, "update without filter" },
        { { { op = "insertOne" } }, "insertOne without doc" },
    }
    for i, case in ipairs(reject_cases) do
        local done_b, err_b = false, nil
        mongo.AsyncBulkWrite("c", case[1], function(e)
            done_b, err_b = true, e
        end)
        T.wait_until(function() return done_b end, 2000, "bulk reject " .. i)
        T.assert_true(type(err_b) == "string" and err_b ~= "",
            "bulk case " .. i .. " should error: " .. case[2])
    end

    -- findOneAndUpdate 选项校验
    local done4, err4 = false, nil
    mongo.AsyncFindOneAndUpdate("c", {}, { ["$set"] = { a = 1 } },
        { return_document = "sideways" }, function(e)
            done4, err4 = true, e
        end)
    T.wait_until(function() return done4 end, 2000, "modify opts invalid")
    T.assert_true(type(err4) == "string" and err4 ~= "", "expected invalid return_document error")
end, { timeout_ms = 10000 })

-- ── 多库契约：Use / Database / Db（不连 Mongo，纯注册层行为）──────────────
T.test("mongo Use / Database / Db handle contract", function()
    -- 非法库名被拒绝
    local ok, err = mongo.Use("")
    T.assert_false(ok, "empty db must be rejected")
    T.assert_true(type(err) == "string" and err ~= "", "empty db reason")

    ok, err = mongo.Use("bad/name")
    T.assert_false(ok, "db with '/' must be rejected")
    T.assert_true(type(err) == "string" and err ~= "", "invalid db reason")

    ok, err = mongo.Use("bad name")
    T.assert_false(ok, "db with space must be rejected")

    local before_db = mongo.Database()
    ok, err = mongo.Use(123)
    T.assert_false(ok, "non-string db must be rejected")
    T.assert_eq(mongo.Database(), before_db, "invalid Use must not change current db")

    T.assert_true(mongo.Use("activity"))
    T.assert_eq(mongo.Database(), "activity")

    -- Db(db) 返回绑定库的句柄，不改变当前默认库
    local h, herr = mongo.Db("gameplay")
    T.assert_true(type(h) == "table", "mongo.Db should return table, got err: " .. tostring(herr))
    T.assert_eq(h.db, "gameplay")
    T.assert_eq(mongo.Database(), "activity", "mongo.Db must not change current db")
    for _, name in ipairs({
        "AsyncPing", "AsyncInsertOne", "AsyncInsertMany", "AsyncFindOne", "AsyncFind",
        "AsyncAggregate", "AsyncCount",
        "AsyncUpdateOne", "AsyncUpdateMany", "AsyncReplaceOne", "AsyncUpsert",
        "AsyncDeleteOne", "AsyncDeleteMany", "AsyncRunCommand",
        "AsyncCreateIndex", "AsyncCreateIndexes", "AsyncDropIndex",
        "AsyncListIndexes", "AsyncDropCollection",
        "AsyncBulkWrite", "AsyncFindOneAndUpdate", "AsyncFindOneAndReplace",
        "AsyncFindOneAndDelete", "Await",
        "SyncPing", "SyncInsertOne", "SyncInsertMany", "SyncFindOne", "SyncFind",
        "SyncAggregate", "SyncCount",
        "SyncUpdateOne", "SyncUpdateMany", "SyncReplaceOne", "SyncUpsert",
        "SyncDeleteOne", "SyncDeleteMany", "SyncRunCommand",
        "SyncCreateIndex", "SyncCreateIndexes", "SyncDropIndex",
        "SyncListIndexes", "SyncDropCollection",
        "SyncBulkWrite", "SyncFindOneAndUpdate", "SyncFindOneAndReplace",
        "SyncFindOneAndDelete",
    }) do
        T.assert_eq(type(h[name]), "function", "handle." .. name .. " should be function")
    end

    local bad_h, bad_err = mongo.Db("bad/db")
    T.assert_eq(bad_h, nil, "invalid db handle must be nil")
    T.assert_true(type(bad_err) == "string" and bad_err ~= "", "invalid db handle reason")

    -- 句柄上的调用同样校验入参并立即回调错误（未建连 + 非法 filter / 空集合）
    local done, got = false, nil
    h:AsyncFindOne("", {}, function(e)
        done, got = true, e
    end)
    T.wait_until(function() return done end, 2000, "handle empty collection callback")
    T.assert_true(type(got) == "string" and got:find("collection name is empty") ~= nil,
        "expected empty collection error, got: " .. tostring(got))

    -- dot 调用与 colon 调用等价
    local done2, got2 = false, nil
    h.AsyncFindOne("c", { 1, 2, 3 }, function(e)
        done2, got2 = true, e
    end)
    T.wait_until(function() return done2 end, 2000, "handle dot invalid filter callback")
    T.assert_true(type(got2) == "string" and got2 ~= "", "expected invalid filter error")

    -- 句柄上的 Await 同样可用：未建连时返回错误而不是挂起；未知方法抛 Lua 错误
    local aerr, adoc = h:Await("FindOne", "c", {})
    T.assert_true(type(aerr) == "string" and aerr ~= "", "handle Await error callback")
    T.assert_eq(adoc, nil)

    local aerr2 = h.Await("FindOne", "c", {}) -- dot 调用等价
    T.assert_true(type(aerr2) == "string" and aerr2 ~= "", "handle Await dot call")

    -- 语法糖：h:SyncFindOne / h.SyncFindOne / h.SyncPing 都不挂起并返回错误
    local serr, sdoc = h:SyncFindOne("c", {})
    T.assert_true(type(serr) == "string" and serr ~= "", "handle Sync colon call")
    T.assert_eq(sdoc, nil)

    local serr2 = h.SyncFindOne("c", {})
    T.assert_true(type(serr2) == "string" and serr2 ~= "", "handle Sync dot call")

    local serr3, spong = h.SyncPing() -- dot 零参不能把 nil 当成 db 传下去
    T.assert_true(type(serr3) == "string" and serr3 ~= "", "handle SyncPing dot call")
    T.assert_false(spong)

    local serr4, sfail = h:SyncPing()
    T.assert_true(type(serr4) == "string" and serr4 ~= "", "handle SyncPing colon call")
    T.assert_false(sfail)

    local mserr, mdoc = mongo.SyncFindOne("c", {})
    T.assert_true(type(mserr) == "string" and mserr ~= "", "mongo SyncFindOne table call")
    T.assert_eq(mdoc, nil)

    local pok, perr = pcall(function()
        return h:Await("NoSuchMethod")
    end)
    T.assert_false(pok, "unknown handle Await method should raise")
    T.assert_true(tostring(perr):find("Unknown async method", 1, true) ~= nil,
        "unknown method message: " .. tostring(perr))
end, { timeout_ms = 10000 })

-- ── 多 database 命名连接的 API 契约（不连 PG，纯注册层行为） ────────
-- 与 db_server 的多 database 模型对齐：pg.Use(db) 切默认连接，
-- pg.Databases() 返回已建立的命名连接列表。
T.test("pg.Use / pg.Databases named connection contract", function()
    T.assert_type(pg.Use, "function")
    T.assert_type(pg.Databases, "function")

    local names = pg.Databases()
    T.assert_type(names, "table")
    for _, name in ipairs(names) do
        T.assert_type(name, "string")
        T.assert_true(pg.Use(name), "declared connection should be selectable: " .. name)
    end

    T.assert_false(pg.Use(""), "empty db name must be rejected")
    T.assert_false(pg.Use("no_such_database"), "unknown db must be rejected")
    T.assert_false(pg.IsConnected(), "unit suite must not hold a live PG connection")
end, { timeout_ms = 5000 })

-- ── 未连接 / 非法参数必须回调错误（避免 Await 永久挂起）───────────────
T.test("pg async calls invoke error callback when not connected", function()
    T.assert_false(pg.IsConnected(), "unit suite must not hold a live PG connection")

    local function expect_err(label, invoke)
        local done, err, fallback = false, nil, nil
        invoke(function(e, v)
            done, err, fallback = true, e, v
        end)
        T.wait_until(function() return done end, 2000, label)
        T.assert_true(type(err) == "string" and err ~= "", label .. " expected error message")
        return fallback
    end

    expect_err("AsyncQuery", function(cb) pg.AsyncQuery("SELECT 1", cb) end)
    T.assert_eq(expect_err("AsyncExecute", function(cb) pg.AsyncExecute("DELETE FROM t", cb) end), 0)
    T.assert_false(expect_err("AsyncBegin", function(cb) pg.AsyncBegin(cb) end))
    T.assert_false(expect_err("AsyncCommit", function(cb) pg.AsyncCommit(cb) end))
    T.assert_false(expect_err("AsyncRollback", function(cb) pg.AsyncRollback(cb) end))
    expect_err("AsyncQuery empty sql", function(cb) pg.AsyncQuery("", cb) end)
    expect_err("AsyncExecute empty sql", function(cb) pg.AsyncExecute("", cb) end)

    local done_close, err_close = false, nil
    pg.AsyncClose(function(e)
        done_close, err_close = true, e
    end)
    T.wait_until(function() return done_close end, 2000, "AsyncClose unconnected")
    T.assert_eq(err_close, "not connected")
end, { timeout_ms = 10000 })

T.test("pg.Await returns errors and preserves nil args", function()
    T.assert_false(pg.IsConnected(), "unit suite must not hold a live PG connection")

    -- 未连接：Await 必须返回错误而不是永久 yield；
    -- 中间 nil 参数不能被截断（table.pack / 显式 unpack 边界）
    local err, n = pg.Await("Execute", "DELETE FROM t WHERE x = $1", nil)
    T.assert_eq(err, "not connected")
    T.assert_eq(n, 0)

    local ok, msg = pcall(function() pg.Await("NoSuchMethod") end)
    T.assert_false(ok, "unknown method should raise")
    T.assert_true(tostring(msg):find("Unknown async method", 1, true) ~= nil,
        "unknown method message: " .. tostring(msg))
end, { timeout_ms = 5000 })

T.test("pg.Sync sugar mirrors Async methods and preserves nil args", function()
    -- 每个 pg.Async<X> 都有对应的 pg.Sync<X>
    local count = 0
    for name, fn in pairs(pg) do
        if type(name) == "string" and type(fn) == "function"
           and name:sub(1, 5) == "Async" then
            count = count + 1
            local sync_name = "Sync" .. name:sub(6)
            T.assert_eq(type(pg[sync_name]), "function", sync_name .. " missing")
        end
    end
    T.assert_true(count >= 7, "expected Async methods on pg table")

    local err, n = pg.SyncExecute("DELETE FROM t WHERE x = $1", nil)
    T.assert_eq(err, "not connected")
    T.assert_eq(n, 0)

    local qerr, rows = pg.SyncQuery("SELECT 1")
    T.assert_eq(qerr, "not connected")
    T.assert_eq(rows, nil)

    local berr, bok = pg.SyncBegin()
    T.assert_eq(berr, "not connected")
    T.assert_false(bok)

    local cerr, cok = pg.SyncConnect({ host = "" })
    T.assert_true(type(cerr) == "string" and cerr ~= "", "SyncConnect invalid config")
    T.assert_false(cok)
end, { timeout_ms = 5000 })

T.test("redis.Await / Sync sugar registered and errors when not connected", function()
    T.assert_eq(type(redis.Await), "function", "redis.Await should be function")

    -- 每个 redis.Async<X> 都有对应的 redis.Sync<X>
    local count = 0
    for name, fn in pairs(redis) do
        if type(name) == "string" and type(fn) == "function"
           and name:sub(1, 5) == "Async" then
            count = count + 1
            local sync_name = "Sync" .. name:sub(6)
            T.assert_eq(type(redis[sync_name]), "function", sync_name .. " missing")
        end
    end
    T.assert_true(count >= 35, "expected Async methods on redis table")

    -- 用桩替换 AsyncGet 验证 SyncGet 走 Await 并透传错值
    local orig_get = redis.AsyncGet
    redis.AsyncGet = function(_, cb)
        cb("stub_error", nil)
    end
    local err, val = redis.SyncGet("gb_unit_sync_key")
    T.assert_eq(err, "stub_error")
    T.assert_eq(val, nil)
    redis.AsyncGet = orig_get

    -- 中间 nil 参数不截断：SyncCall("SET", "k", nil, "v")
    local orig_call = redis.AsyncCall
    local seen = nil
    redis.AsyncCall = function(cmd, ...)
        local args = table.pack(...)
        local cb = args[args.n]
        seen = { cmd = cmd, n = args.n - 1, a1 = args[1], a2 = args[2], a3 = args[3] }
        cb("", "ok")
    end
    local cerr, out = redis.SyncCall("SET", "k", nil, "v")
    redis.AsyncCall = orig_call
    T.assert_eq(cerr, "")
    T.assert_eq(out, "ok")
    T.assert_eq(seen.cmd, "SET")
    T.assert_eq(seen.n, 3)
    T.assert_eq(seen.a1, "k")
    T.assert_eq(seen.a2, nil)
    T.assert_eq(seen.a3, "v")

    local ok, msg = pcall(function() return redis.Await("NoSuchMethod") end)
    T.assert_false(ok, "unknown redis Await method should raise")
    T.assert_true(tostring(msg):find("Unknown async method", 1, true) ~= nil,
        "unknown method message: " .. tostring(msg))
end, { timeout_ms = 5000 })
