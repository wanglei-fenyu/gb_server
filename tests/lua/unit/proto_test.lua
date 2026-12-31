-- ============================================================================
-- tests/lua/unit/proto_test.lua — protobuf 消息 Lua 绑定测试（TestMsg）
-- ============================================================================

local T = luatest

T.describe("proto TestMsg", function()

    T.test("构造与默认值", function()
        T.assert_eq(type(TestMsg), "table")
        T.assert_eq(type(TestMsg.new), "function")
        local m = TestMsg.new()
        T.assert_not_nil(m)
        T.assert_eq(m:msg(), "")
        T.assert_eq(m:index(), 0)
        T.assert_eq(m:person_size(), 0)
    end)

    T.test("set_msg / msg 往返", function()
        local m = TestMsg.new()
        m:set_msg("hello protobuf")
        T.assert_eq(m:msg(), "hello protobuf")
        m:set_msg("")
        T.assert_eq(m:msg(), "")
        m:set_msg("中文消息")
        T.assert_eq(m:msg(), "中文消息")
    end)

    T.test("set_index / index 往返（含边界值）", function()
        local m = TestMsg.new()
        for _, v in ipairs({ 1, -1, 42, 2147483647, -2147483648 }) do
            m:set_index(v)
            T.assert_eq(m:index(), v, "index=" .. tostring(v))
        end
    end)

    T.test(" repeated person：add / person / person_size", function()
        local m = TestMsg.new()
        m:add_person(0, "alice")
        m:add_person(1, "bob")
        m:add_person(2, "carol")
        T.assert_eq(m:person_size(), 3)
        T.assert_eq(m:person(0), "alice")
        T.assert_eq(m:person(1), "bob")
        T.assert_eq(m:person(2), "carol")
    end)

    T.test("clear_msg / clear_index / clear_person", function()
        local m = TestMsg.new()
        m:set_msg("x")
        m:set_index(9)
        m:add_person(0, "p1")
        T.assert_eq(m:person_size(), 1)

        m:clear_msg()
        T.assert_eq(m:msg(), "")
        m:clear_index()
        T.assert_eq(m:index(), 0)
        m:clear_person()
        T.assert_eq(m:person_size(), 0)
    end)

    T.test("create_msg 辅助函数", function()
        local m = create_msg("TestMsg")
        T.assert_not_nil(m)
        m:set_msg("via create_msg")
        T.assert_eq(m:msg(), "via create_msg")

        -- 未知类型只记录错误日志并返回 nil，不应抛错
        local missing = create_msg("NoSuchProtoType")
        T.assert_nil(missing)
    end)

    T.test("两个 TestMsg 实例互不影响", function()
        local a = TestMsg.new()
        local b = TestMsg.new()
        a:set_msg("A")
        a:set_index(1)
        a:add_person(0, "pa")
        b:set_msg("B")
        T.assert_eq(a:msg(), "A")
        T.assert_eq(b:msg(), "B")
        T.assert_eq(a:person_size(), 1)
        T.assert_eq(b:person_size(), 0)
    end)

end)

-- 按功能域拆分后的全部 proto 都由 proto_to_lua.py 自动注册（不再只有 TestMsg）。
T.describe("proto 全量注册（按域 proto 自动绑定）", function()

    T.test("common: Ping / Pong（uint64 字段）", function()
        local ping = create_msg("Ping")
        T.assert_not_nil(ping)
        ping:set_timestamp_ms(123456789)
        T.assert_eq(ping:timestamp_ms(), 123456789)
        ping:clear_timestamp_ms()
        T.assert_eq(ping:timestamp_ms(), 0)

        local pong = create_msg("Pong")
        T.assert_not_nil(pong)
        pong:set_timestamp_ms(42)
        T.assert_eq(pong:timestamp_ms(), 42)
    end)

    T.test("player: PlayerDataGetReq / PlayerDataSetReq", function()
        local get = create_msg("PlayerDataGetReq")
        T.assert_not_nil(get)
        get:set_player_id(1001)
        get:set_sequence(7)
        get:set_token("tok")
        T.assert_eq(get:player_id(), 1001)
        T.assert_eq(get:sequence(), 7)
        T.assert_eq(get:token(), "tok")

        local set = create_msg("PlayerDataSetReq")
        T.assert_not_nil(set)
        set:set_player_id(1001)
        set:set_level(12)
        set:set_exp(3456)
        T.assert_eq(set:level(), 12)
        T.assert_eq(set:exp(), 3456)
    end)

    T.test("route / auth: RouteRequest、LoginReq 可用", function()
        local route = create_msg("RouteRequest")
        T.assert_not_nil(route)
        route:set_player_id(99)
        route:set_game_instance(2)
        T.assert_eq(route:player_id(), 99)
        T.assert_eq(route:game_instance(), 2)

        local login = create_msg("LoginReq")
        T.assert_not_nil(login)
        login:set_username("alice")
        login:set_password("secret123")
        T.assert_eq(login:username(), "alice")
    end)

    T.test("未知类型仍返回 nil", function()
        T.assert_nil(create_msg("NotARealMessage"))
    end)

end)
