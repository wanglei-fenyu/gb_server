-- ============================================================================
-- tests/lua/unit/registration_test.lua — net.Listen/UnListen 与 http 路由注册冒烟
-- ============================================================================

local T = luatest

T.describe("listener registration", function()

    T.test("net.Listen / net.UnListen 注册与注销", function()
        local handler = function(session, message) end
        -- 3 参形式（type, handler, protoName）
        T.assert_true(pcall(function()
            net.Listen(20001, handler, "")
        end), "net.Listen 普通注册失败")
        T.assert_true(pcall(function()
            net.UnListen(20001, "", 0)
        end), "net.UnListen 注销失败")

        -- 2 参形式（protoName 省略，走默认空串）
        T.assert_true(pcall(function()
            net.Listen(20002, handler)
        end), "net.Listen(省略 protoName) 注册失败")
        T.assert_true(pcall(function()
            net.UnListen(20002, "", 0)
        end))

        -- 带 protoName 注册
        T.assert_true(pcall(function()
            net.Listen(20004, handler, "TestMsg")
        end), "net.Listen(带 protoName) 注册失败")
        T.assert_true(pcall(function()
            net.UnListen(20004, "", 0)
        end))
    end)

    T.test("重复注册同一 type 覆盖旧回调", function()
        T.assert_true(pcall(function()
            net.Listen(20003, function() end)
            net.Listen(20003, function() end)
            net.UnListen(20003, "", 0)
        end))
    end)

    T.test("注销未注册的 type 只记日志不抛错", function()
        T.assert_true(pcall(function()
            net.UnListen(29999, "", 0)
        end))
    end)

    T.test("http.Get / http.Post / http.Listen 注册不抛错", function()
        T.assert_eq(type(http.Get), "function")
        T.assert_eq(type(http.Post), "function")
        T.assert_eq(type(http.Listen), "function")
        T.assert_eq(type(https.Get), "function")

        T.assert_true(pcall(function()
            http.Get("/lua_unit_test/ping", function(res, req) end)
            http.Post("/lua_unit_test/echo", function(res, req) end)
            http.Get("/lua_unit_test/uid", function(res, req) end, { uid = "query:uid" })
            http.Listen("put", "/lua_unit_test/put", function(res, req) end)
            https.Get("/lua_unit_test/https_ping", function(res, req) end)
        end), "http 路由注册失败")
    end)

    T.test("nats.SubscribeShardedType 按消息编号登记不抛错", function()
        T.assert_eq(type(nats.SubscribeShardedType), "function")
        -- 4 参（raw）与 5 参（带 mode）两种形式，均只登记、不依赖 NATS 连接
        T.assert_true(pcall(function()
            nats.SubscribeShardedType("gb.lua.unit.shardtype.probe", "", 79998,
                function(meta_tbl, body, reply_to) end)
        end), "SubscribeShardedType(raw) 登记失败")
        T.assert_true(pcall(function()
            nats.SubscribeShardedType("gb.lua.unit.shardtype.probe", "", 79997,
                function(meta_tbl, values, reply_to) end, "msgpack")
        end), "SubscribeShardedType(msgpack) 登记失败")
    end)

end)
