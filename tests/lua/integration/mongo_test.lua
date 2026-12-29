-- ============================================================================
-- tests/lua/integration/mongo_test.lua
--
-- MongoDB Lua 绑定集成测试（依赖外部 MongoDB，由 .env / GB_TEST_MONGO_* 提供）。
-- 覆盖：Connect/IsConnected、Ping、InsertOne/InsertMany/FindOne/Find/Count、Aggregate、
--       UpdateOne/UpdateMany（含 pipeline）/Upsert/ReplaceOne、DeleteOne/DeleteMany、
--       RunCommand、CreateIndexes/ListIndexes/DropIndex/DropCollection、
--       BulkWrite、FindOneAndUpdate/Replace/Delete（原子读改）、
--       Await 协程风格、错误语义与 int64 精度。
--
-- 约定：所有回调签名 callback(err, ...)，err == "" 表示成功。
-- 所有用例幂等：集合名带进程运行后缀，执行前清理，结束后删除。
-- ============================================================================

local T   = luatest
local env = dofile(_gb_lua_root .. "/lib/env.lua")

-- 库名/集合名由业务代码定义（配置中不写）；测试用固定库名 + 运行后缀集合名
local DB     = "gb_lua_test"
local DB_ALT = "gb_lua_test_alt"
local COLL   = "gb_lua_test_mongo_" .. env.run_id

local function err_is_non_empty(e)
    return type(e) == "string" and e ~= ""
end

local function ensure_mongo()
    if not mongo.IsConnected() then
        local ok = mongo.Connect(env.mongo)
        T.assert_true(ok, "mongo.Connect failed (" .. env.mongo.host .. ":" .. tostring(env.mongo.port) .. ")")
    end
    -- 每个用例从主测试库开始，避免上一个用例留下的当前库影响
    local used, uerr = mongo.Use(DB)
    T.assert_true(used, "mongo.Use(" .. DB .. ") failed: " .. tostring(uerr))
end

--- 清理整个测试集合（删除全部文档）
local function clear_coll(coll)
    local done, got_err = false, nil
    mongo.AsyncDeleteMany(coll, {}, function(err, n)
        done, got_err = true, err
    end)
    T.wait_until(function() return done end, 5000, "cleanup deleteMany " .. coll)
    T.assert_eq(got_err, "")
end

-- ── 1. Connect + Ping ──────────────────────────────────────────────
T.test("connect and ping", function()
    ensure_mongo()
    T.assert_true(mongo.IsConnected(), "mongo.IsConnected() should be true after connect")

    local done, got_err, got_ok = false, nil, nil
    mongo.AsyncPing(function(err, ok)
        done, got_err, got_ok = true, err, ok
    end)
    T.wait_until(function() return done end, 5000, "AsyncPing")
    T.assert_eq(got_err, "")
    T.assert_true(got_ok, "AsyncPing ok flag")
end, { timeout_ms = 15000 })

-- ── 2. InsertOne + FindOne + int64 精度 + 文档/数组映射 ──────────────
T.test("insert and find one", function()
    ensure_mongo()
    clear_coll(COLL)

    local pid = 9007199254740993 -- > 2^53，验证 int64 不经 double 丢失
    local done, got_err, got_ok = false, nil, nil
    mongo.AsyncInsertOne(COLL, {
        _id    = pid,
        name   = "alice",
        score  = 1.5,
        active = true,
        tags   = { "a", "b", "c" },
        nested = { x = 42, list = { 1, 2, 3 } },
    }, function(err, ok)
        done, got_err, got_ok = true, err, ok
    end)
    T.wait_until(function() return done end, 5000, "InsertOne")
    T.assert_eq(got_err, "")
    T.assert_true(got_ok, "insert should return ok=true")

    done, got_err = false, nil
    local doc
    mongo.AsyncFindOne(COLL, { _id = pid }, function(err, d)
        done, got_err, doc = true, err, d
    end)
    T.wait_until(function() return done end, 5000, "FindOne")
    T.assert_eq(got_err, "")
    T.assert_true(doc ~= nil, "document should exist")
    T.assert_eq(doc._id, pid)
    T.assert_eq(doc.name, "alice")
    T.assert_eq(doc.score, 1.5)
    T.assert_eq(doc.active, true)
    T.assert_eq(#doc.tags, 3)
    T.assert_eq(doc.tags[2], "b")
    T.assert_eq(doc.nested.x, 42)
    T.assert_eq(doc.nested.list[3], 3)

    -- 不存在的文档返回 nil 且无错误
    done, got_err, doc = false, nil, "sentinel"
    mongo.AsyncFindOne(COLL, { _id = 999999 }, function(err, d)
        done, got_err, doc = true, err, d
    end)
    T.wait_until(function() return done end, 5000, "FindOne missing")
    T.assert_eq(got_err, "")
    T.assert_eq(doc, nil)
end, { timeout_ms = 15000 })

-- ── 3. Find + 选项（sort / limit / skip / projection） + Count ───────
T.test("find with options and count", function()
    ensure_mongo()
    clear_coll(COLL)

    local value = 0
    local function insert(n)
        local done, err = false, nil
        mongo.AsyncInsertOne(COLL, { _id = n, name = "u" .. n, level = n % 2 }, function(e)
            done, err = true, e
        end)
        T.wait_until(function() return done end, 5000, "insert " .. n)
        T.assert_eq(err, "")
    end
    for i = 1, 5 do
        insert(i)
        value = value + 1
    end

    local done, got_err, docs = false, nil, nil
    mongo.AsyncFind(COLL, {}, { sort = { _id = -1 }, limit = 2, skip = 1,
        projection = { name = 1 } }, function(err, d)
        done, got_err, docs = true, err, d
    end)
    T.wait_until(function() return done end, 5000, "Find")
    T.assert_eq(got_err, "")
    T.assert_eq(#docs, 2)
    T.assert_eq(docs[1]._id, 4)
    T.assert_eq(docs[1].name, "u4")
    T.assert_eq(docs[2]._id, 3)

    done, got_err, docs = false, nil, nil
    mongo.AsyncFind(COLL, { level = 1 }, function(err, d)
        done, got_err, docs = true, err, d
    end)
    T.wait_until(function() return done end, 5000, "Find filter")
    T.assert_eq(got_err, "")
    T.assert_eq(#docs, 3)

    local count
    done, got_err, count = false, nil, nil
    mongo.AsyncCount(COLL, { level = 1 }, function(err, n)
        done, got_err, count = true, err, n
    end)
    T.wait_until(function() return done end, 5000, "Count")
    T.assert_eq(got_err, "")
    T.assert_eq(count, 3)
end, { timeout_ms = 20000 })

-- ── 4. UpdateOne / UpdateMany / Upsert / ReplaceOne ──────────────────
T.test("update upsert replace", function()
    ensure_mongo()
    clear_coll(COLL)

    local function insert(id, level)
        local done, err = false, nil
        mongo.AsyncInsertOne(COLL, { _id = id, level = level }, function(e)
            done, err = true, e
        end)
        T.wait_until(function() return done end, 5000, "insert")
        T.assert_eq(err, "")
    end
    insert(1, 10)
    insert(2, 10)

    -- UpdateOne
    local done, got_err, res = false, nil, nil
    mongo.AsyncUpdateOne(COLL, { _id = 1 }, { ["$set"] = { level = 11 } }, function(err, r)
        done, got_err, res = true, err, r
    end)
    T.wait_until(function() return done end, 5000, "UpdateOne")
    T.assert_eq(got_err, "")
    T.assert_eq(res.matched, 1)
    T.assert_eq(res.modified, 1)
    T.assert_false(res.upserted)

    -- UpdateOne 未命中：matched=0，不修改
    done, got_err, res = false, nil, nil
    mongo.AsyncUpdateOne(COLL, { _id = 404 }, { ["$set"] = { level = 0 } }, function(err, r)
        done, got_err, res = true, err, r
    end)
    T.wait_until(function() return done end, 5000, "UpdateOne missing")
    T.assert_eq(got_err, "")
    T.assert_eq(res.matched, 0)
    T.assert_false(res.upserted)

    -- UpdateMany
    done, got_err, res = false, nil, nil
    mongo.AsyncUpdateMany(COLL, { level = { ["$gte"] = 10 } }, { ["$inc"] = { level = 1 } }, function(err, r)
        done, got_err, res = true, err, r
    end)
    T.wait_until(function() return done end, 5000, "UpdateMany")
    T.assert_eq(got_err, "")
    T.assert_eq(res.matched, 2)
    T.assert_eq(res.modified, 2)

    -- Upsert（语法糖 = UpdateOne + upsert=true）
    done, got_err, res = false, nil, nil
    mongo.AsyncUpsert(COLL, { _id = 3 }, { ["$set"] = { level = 30 } }, function(err, r)
        done, got_err, res = true, err, r
    end)
    T.wait_until(function() return done end, 5000, "Upsert")
    T.assert_eq(got_err, "")
    T.assert_true(res.upserted, "upsert should report upserted=true")

    -- Upsert 已存在：只修改不插入
    done, got_err, res = false, nil, nil
    mongo.AsyncUpsert(COLL, { _id = 3 }, { ["$set"] = { level = 31 } }, function(err, r)
        done, got_err, res = true, err, r
    end)
    T.wait_until(function() return done end, 5000, "Upsert existing")
    T.assert_eq(got_err, "")
    T.assert_false(res.upserted)
    T.assert_eq(res.matched, 1)

    -- ReplaceOne 替换整份文档（保留 _id）
    done, got_err, res = false, nil, nil
    mongo.AsyncReplaceOne(COLL, { _id = 2 }, { level = 99, replaced = true }, function(err, r)
        done, got_err, res = true, err, r
    end)
    T.wait_until(function() return done end, 5000, "ReplaceOne")
    T.assert_eq(got_err, "")
    T.assert_eq(res.matched, 1)

    local doc
    done, got_err = false, nil
    mongo.AsyncFindOne(COLL, { _id = 2 }, function(err, d)
        done, got_err, doc = true, err, d
    end)
    T.wait_until(function() return done end, 5000, "FindOne after replace")
    T.assert_eq(got_err, "")
    T.assert_eq(doc.level, 99)
    T.assert_eq(doc.replaced, true)
end, { timeout_ms = 20000 })

-- ── 5. DeleteOne / DeleteMany / RunCommand ───────────────────────────
T.test("delete and run command", function()
    ensure_mongo()
    clear_coll(COLL)

    local function insert(id)
        local done, err = false, nil
        mongo.AsyncInsertOne(COLL, { _id = id, v = id }, function(e)
            done, err = true, e
        end)
        T.wait_until(function() return done end, 5000, "insert")
        T.assert_eq(err, "")
    end
    insert(1)
    insert(2)
    insert(3)

    local done, got_err, n = false, nil, nil
    mongo.AsyncDeleteOne(COLL, { _id = 1 }, function(err, count)
        done, got_err, n = true, err, count
    end)
    T.wait_until(function() return done end, 5000, "DeleteOne")
    T.assert_eq(got_err, "")
    T.assert_eq(n, 1)

    done, got_err, n = false, nil, nil
    mongo.AsyncDeleteMany(COLL, {}, function(err, count)
        done, got_err, n = true, err, count
    end)
    T.wait_until(function() return done end, 5000, "DeleteMany")
    T.assert_eq(got_err, "")
    T.assert_eq(n, 2)

    -- RunCommand ping
    local doc
    done, got_err, doc = false, nil, nil
    mongo.AsyncRunCommand({ ping = 1 }, function(err, d)
        done, got_err, doc = true, err, d
    end)
    T.wait_until(function() return done end, 5000, "RunCommand")
    T.assert_eq(got_err, "")
    T.assert_true(doc ~= nil and doc.ok == 1, "ping command should return ok=1")
end, { timeout_ms = 20000 })

-- ── 6. 参数错误与驱动错误语义 ────────────────────────────────────────
T.test("error semantics", function()
    ensure_mongo()

    -- 空集合名
    local done, got_err, ok = false, nil, nil
    mongo.AsyncInsertOne("", { a = 1 }, function(err, o)
        done, got_err, ok = true, err, o
    end)
    T.wait_until(function() return done end, 5000, "empty collection")
    T.assert_true(err_is_non_empty(got_err), "empty collection should error")
    T.assert_false(ok, "empty collection ok=false")

    -- 非法 filter（array-like 顶层表）
    done, got_err = false, nil
    mongo.AsyncFindOne(COLL, { 1, 2, 3 }, function(err, d)
        done, got_err = true, err
    end)
    T.wait_until(function() return done end, 5000, "invalid filter")
    T.assert_true(err_is_non_empty(got_err), "array-like filter should error")

    -- 重复 _id 触发驱动错误（E11000）
    clear_coll(COLL)
    local d1, e1 = false, nil
    mongo.AsyncInsertOne(COLL, { _id = 1 }, function(err)
        d1, e1 = true, err
    end)
    T.wait_until(function() return d1 end, 5000, "insert first")
    T.assert_eq(e1, "")
    local d2, e2, ok2 = false, nil, nil
    mongo.AsyncInsertOne(COLL, { _id = 1 }, function(err, o)
        d2, e2, ok2 = true, err, o
    end)
    T.wait_until(function() return d2 end, 5000, "insert duplicate")
    T.assert_true(err_is_non_empty(e2), "duplicate key should error")
    T.assert_false(ok2, "duplicate key ok=false")
    clear_coll(COLL)
end, { timeout_ms = 20000 })

-- ── 7. Await 协程风格 ────────────────────────────────────────────────
T.test("await coroutine style", function()
    ensure_mongo()
    clear_coll(COLL)

    local err, ok = mongo.Await("InsertOne", COLL, { _id = 1, level = 5 })
    T.assert_eq(err, "")
    T.assert_true(ok)

    local err2, doc = mongo.Await("FindOne", COLL, { _id = 1 })
    T.assert_eq(err2, "")
    T.assert_eq(doc.level, 5)

    local err3, res = mongo.Await("UpdateOne", COLL, { _id = 1 }, { ["$set"] = { level = 6 } })
    T.assert_eq(err3, "")
    T.assert_eq(res.modified, 1)

    local err4, count = mongo.Await("Count", COLL, {})
    T.assert_eq(err4, "")
    T.assert_eq(count, 1)

    local err5, docs = mongo.Await("Find", COLL, {}, { limit = 10 })
    T.assert_eq(err5, "")
    T.assert_eq(#docs, 1)

    local err6, n = mongo.Await("DeleteMany", COLL, {})
    T.assert_eq(err6, "")
    T.assert_eq(n, 1)

    -- Sync 语法糖（当前库 + Db 句柄）
    local serr, sok = mongo.SyncInsertOne(COLL, { _id = 2, level = 7 })
    T.assert_eq(serr, "")
    T.assert_true(sok)
    local serr2, sdoc = mongo.SyncFindOne(COLL, { _id = 2 })
    T.assert_eq(serr2, "")
    T.assert_eq(sdoc.level, 7)
    local h = mongo.Db(DB)
    local serr3, sdocs = h:SyncFind(COLL, {}, { limit = 10 })
    T.assert_eq(serr3, "")
    T.assert_eq(#sdocs, 1)
    local serr4, sdoc2 = h.SyncFindOne(COLL, { _id = 2 }) -- dot 调用等价
    T.assert_eq(serr4, "")
    T.assert_eq(sdoc2.level, 7)
    local serr5, sdel = mongo.SyncDeleteMany(COLL, {})
    T.assert_eq(serr5, "")
    T.assert_eq(sdel, 1)

    -- 未知方法应抛 Lua 错误
    local pok, perr = pcall(function()
        return mongo.Await("NoSuchMethod", COLL, {})
    end)
    T.assert_false(pok, "unknown Await method should raise")
    T.assert_true(err_is_non_empty(perr), "unknown method error message")
end, { timeout_ms = 20000 })

-- ── 8. 多库：mongo.Use 切换 + mongo.Db 句柄隔离 ──────────────────────
T.test("multi database and Db handle", function()
    ensure_mongo()

    local function delete_all(target, label)
        local err, n = target:Await("DeleteMany", COLL, {})
        T.assert_eq(err, "", label .. " cleanup deleteMany")
        T.assert_true(type(n) == "number", label .. " cleanup count")
    end

    local hA = mongo.Db(DB)
    local hB = mongo.Db(DB_ALT)
    T.assert_true(hA ~= nil and hB ~= nil, "mongo.Db should return handles")
    T.assert_eq(hA.db, DB)
    T.assert_eq(hB.db, DB_ALT)
    delete_all(hA, "main")
    delete_all(hB, "alt")

    -- 主库通过当前库（mongo.Use 设定的 DB）写入
    local err, ok = mongo.Await("InsertOne", COLL, { _id = 1, where = "main" })
    T.assert_eq(err, "")
    T.assert_true(ok)

    -- 切到另一个库：同一个集合名、同一个 _id，写入互不影响
    T.assert_true(mongo.Use(DB_ALT))
    T.assert_eq(mongo.Database(), DB_ALT)
    err, ok = mongo.Await("InsertOne", COLL, { _id = 1, where = "alt" })
    T.assert_eq(err, "")
    T.assert_true(ok)
    err, ok = mongo.Await("InsertOne", COLL, { _id = 2, where = "alt-only" })
    T.assert_eq(err, "")
    T.assert_true(ok)

    -- 当前库是 DB_ALT：mongo.Async* 看到的是 alt 的数据
    local e_cur, docs = mongo.Await("Find", COLL, {}, { sort = { _id = 1 } })
    T.assert_eq(e_cur, "")
    T.assert_eq(#docs, 2)
    T.assert_eq(docs[1].where, "alt")
    T.assert_eq(docs[1]._id, 1)

    -- 句柄绑定库：不受 mongo.Use 影响，hA 仍读到主库
    local e_a, doc_a = hA:Await("FindOne", COLL, { _id = 1 })
    T.assert_eq(e_a, "")
    T.assert_true(doc_a ~= nil, "hA should see main db doc")
    T.assert_eq(doc_a.where, "main")
    local e_a2, doc_a2 = hA:Await("FindOne", COLL, { _id = 2 })
    T.assert_eq(e_a2, "")
    T.assert_eq(doc_a2, nil, "hA must not see alt-only doc")

    local e_b, doc_b = hB:Await("FindOne", COLL, { _id = 1 })
    T.assert_eq(e_b, "")
    T.assert_eq(doc_b.where, "alt")

    -- 句柄写入也落在绑定库（此时当前库仍是 DB_ALT）
    T.assert_true(mongo.Use(DB))
    local e_hb, ok_hb = hB:Await("InsertOne", COLL, { _id = 3, where = "alt-handle" })
    T.assert_eq(e_hb, "")
    T.assert_true(ok_hb)
    local e_check, doc_check = mongo.Await("FindOne", COLL, { _id = 3 })
    T.assert_eq(e_check, "")
    T.assert_eq(doc_check, nil, "main db must not see hB insert")

    -- 计数按库隔离
    local e_ca, cnt_a = hA:Await("Count", COLL, {})
    T.assert_eq(e_ca, "")
    T.assert_eq(cnt_a, 1)
    local e_cb, cnt_b = hB:Await("Count", COLL, {})
    T.assert_eq(e_cb, "")
    T.assert_eq(cnt_b, 3)

    -- 非法库名被拒绝
    local bad_h, bad_err = mongo.Db("bad/db")
    T.assert_eq(bad_h, nil)
    T.assert_true(err_is_non_empty(bad_err), "invalid db handle should return error")
    local use_ok, use_err = mongo.Use("bad name")
    T.assert_false(use_ok)
    T.assert_true(err_is_non_empty(use_err), "invalid Use should return error")
    T.assert_eq(mongo.Database(), DB, "failed Use must keep current db")

    delete_all(hA, "main")
    delete_all(hB, "alt")
end, { timeout_ms = 30000 })

-- ── 9. 批量插入 / 聚合 pipeline / 管道更新 / 索引与集合管理 ──────────────
T.test("insert many, aggregate, pipeline update, index and collection management", function()
    ensure_mongo()
    clear_coll(COLL)

    -- InsertMany（回调风格）
    local docs = {}
    for i = 1, 4 do
        docs[i] = { _id = i, grp = "a", score = i * 10 }
    end
    local done, got_err, res = false, nil, nil
    mongo.AsyncInsertMany(COLL, docs, function(err, r)
        done, got_err, res = true, err, r
    end)
    T.wait_until(function() return done end, 5000, "InsertMany")
    T.assert_eq(got_err, "")
    T.assert_eq(res.inserted, 4)
    T.assert_eq(#res.ids, 4)
    T.assert_eq(res.ids[1], "1")

    -- 空文档数组在客户端校验阶段直接报错
    local done_bad, err_bad = false, nil
    mongo.AsyncInsertMany(COLL, {}, function(err)
        done_bad, err_bad = true, err
    end)
    T.wait_until(function() return done_bad end, 5000, "InsertMany empty")
    T.assert_true(err_is_non_empty(err_bad), "empty docs should error")

    -- Aggregate pipeline: $match + $group
    local pipeline = {
        { ["$match"] = { score = { ["$gte"] = 20 } } },
        { ["$group"] = { _id = "$grp", total = { ["$sum"] = "$score" } } },
    }
    local aerr, adocs = mongo.Await("Aggregate", COLL, pipeline)
    T.assert_eq(aerr, "")
    T.assert_eq(#adocs, 1)
    T.assert_eq(adocs[1].total, 90)

    -- 管道更新：update 传数组形态自动走 pipeline（$set + $add）
    local uerr, ures = mongo.Await("UpdateMany", COLL, { grp = "a" },
        { { ["$set"] = { score = { ["$add"] = { "$score", 1 } } } } })
    T.assert_eq(uerr, "")
    T.assert_eq(ures.matched, 4)
    T.assert_eq(ures.modified, 4)
    local verr, doc1 = mongo.Await("FindOne", COLL, { _id = 1 })
    T.assert_eq(verr, "")
    T.assert_eq(doc1.score, 11)

    -- 索引管理：批量创建 / 列举 / 唯一约束 / 删除
    local cerr, cok = mongo.Await("CreateIndexes", COLL, {
        { keys = { score = -1 }, name = "idx_score", unique = true },
        { keys = { grp = 1 }, name = "idx_grp" },
    })
    T.assert_eq(cerr, "")
    T.assert_true(cok)

    local lerr, idxs = mongo.Await("ListIndexes", COLL)
    T.assert_eq(lerr, "")
    local names = {}
    for _, idx in ipairs(idxs) do
        names[idx.name] = true
    end
    T.assert_true(names["idx_score"] == true and names["idx_grp"] == true, "indexes listed")

    -- 唯一索引 idx_score 拦截重复 score（21 已存在）
    local derr, dok = mongo.Await("InsertOne", COLL, { _id = 99, score = 21 })
    T.assert_true(err_is_non_empty(derr), "duplicate score should fail")
    T.assert_false(dok)

    local drerr, drok = mongo.Await("DropIndex", COLL, "idx_score")
    T.assert_eq(drerr, "")
    T.assert_true(drok)

    -- 原生 RunCommand（collStats；签名 (cmd, callback)，无 coll 参数）
    local rerr, rdoc = mongo.Await("RunCommand", { collStats = COLL })
    T.assert_eq(rerr, "")
    T.assert_true(rdoc ~= nil and rdoc.count == 4, "collStats count should be 4")

    -- Sync 语法糖 + Db 句柄
    local serr, sres = mongo.SyncInsertMany(COLL, {
        { _id = 100, grp = "b" },
        { _id = 101, grp = "b" },
    })
    T.assert_eq(serr, "")
    T.assert_eq(sres.inserted, 2)
    local h = mongo.Db(DB)
    local serr2, sidx = h:SyncListIndexes(COLL)
    T.assert_eq(serr2, "")
    T.assert_true(#sidx >= 2)

    -- 删除集合
    local dc_err, dc_ok = h:SyncDropCollection(COLL)
    T.assert_eq(dc_err, "")
    T.assert_true(dc_ok)
end, { timeout_ms = 30000 })

-- ── 10. 批量写 bulkWrite 与原子读改 findOneAndUpdate / Replace / Delete ──
T.test("bulk write and findOneAnd* atomic modify", function()
    ensure_mongo()
    clear_coll(COLL)

    local done, ierr, ires = false, nil, nil
    mongo.AsyncInsertMany(COLL, {
        { _id = 1, v = 10 },
        { _id = 2, v = 20 },
        { _id = 3, v = 30 },
    }, function(err, r)
        done, ierr, ires = true, err, r
    end)
    T.wait_until(function() return done end, 5000, "insert docs for bulk")
    T.assert_eq(ierr, "")
    T.assert_eq(ires.inserted, 3)

    -- 混合批量写：insertOne + updateOne + updateMany(pipeline) + replaceOne + deleteOne
    local berr, bres = mongo.SyncBulkWrite(COLL, {
        { op = "insertOne", doc = { _id = 4, v = 40 } },
        { op = "updateOne", filter = { _id = 1 }, update = { ["$set"] = { tag = "a" } } },
        { op = "updateMany", filter = {}, update = {
            { ["$set"] = { v = { ["$add"] = { "$v", 1 } } } },
        } },
        { op = "replaceOne", filter = { _id = 2 }, doc = { _id = 2, v = 99 } },
        { op = "deleteOne", filter = { _id = 3 } },
    })
    T.assert_eq(berr, "")
    T.assert_eq(bres.inserted, 1)
    T.assert_eq(bres.deleted, 1)
    T.assert_eq(bres.upserted, 0)
    -- updateOne(1) + updateMany(4，含本次插入的 _id=4) + replaceOne(1) = 6
    T.assert_eq(bres.matched, 6)
    T.assert_eq(bres.modified, 6)

    local derr, docs = mongo.SyncFind(COLL, {}, { sort = { _id = 1 } })
    T.assert_eq(derr, "")
    T.assert_eq(#docs, 3)
    T.assert_eq(docs[1].v, 11)
    T.assert_eq(docs[1].tag, "a")
    T.assert_eq(docs[2].v, 99)
    T.assert_eq(docs[3].v, 41)

    -- 空操作数组 / 未知 op 在客户端校验阶段报错
    local empty_err = select(1, mongo.SyncBulkWrite(COLL, {}))
    T.assert_true(err_is_non_empty(empty_err), "empty bulk ops should error")
    local bad_err = select(1, mongo.SyncBulkWrite(COLL, { { op = "upsertOne", filter = {} } }))
    T.assert_true(err_is_non_empty(bad_err), "unknown bulk op should error")

    -- 原子读改：默认返回改前文档
    local uerr, before = mongo.SyncFindOneAndUpdate(COLL, { _id = 1 },
        { ["$inc"] = { v = 1 } })
    T.assert_eq(uerr, "")
    T.assert_eq(before.v, 11)

    -- return_document = "after" 返回改后文档
    local uerr2, after = mongo.SyncFindOneAndUpdate(COLL, { _id = 1 },
        { ["$inc"] = { v = 1 } }, { return_document = "after" })
    T.assert_eq(uerr2, "")
    T.assert_eq(after.v, 13)

    -- pipeline 更新 + 改后返回 + projection 投影
    local perr, pafter = mongo.Await("FindOneAndUpdate", COLL, { _id = 1 },
        { { ["$set"] = { v = { ["$add"] = { "$v", 10 } } } } },
        { return_document = "after", projection = { v = 1, _id = 0 } })
    T.assert_eq(perr, "")
    T.assert_eq(pafter.v, 23)
    T.assert_eq(pafter._id, nil)

    -- upsert 未命中时插入并返回新文档
    local uperr, updoc = mongo.SyncFindOneAndUpdate(COLL, { _id = 9 },
        { ["$set"] = { v = 5 } }, { upsert = true, return_after = true })
    T.assert_eq(uperr, "")
    T.assert_eq(updoc.v, 5)

    -- findOneAndReplace：默认返回替换前文档
    local rerr, rold = mongo.SyncFindOneAndReplace(COLL, { _id = 9 },
        { _id = 9, v = 77 })
    T.assert_eq(rerr, "")
    T.assert_eq(rold.v, 5)
    local ferr_r, rnew = mongo.SyncFindOne(COLL, { _id = 9 })
    T.assert_eq(ferr_r, "")
    T.assert_eq(rnew.v, 77)

    -- findOneAndDelete：返回被删文档；再次删除返回 nil
    local ferr, fdel = mongo.Await("FindOneAndDelete", COLL, { _id = 9 })
    T.assert_eq(ferr, "")
    T.assert_eq(fdel.v, 77)
    local ferr2, fdel2 = mongo.SyncFindOneAndDelete(COLL, { _id = 9 })
    T.assert_eq(ferr2, "")
    T.assert_eq(fdel2, nil)

    clear_coll(COLL)
end, { timeout_ms = 30000 })
