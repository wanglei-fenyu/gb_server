-- ============================================================================
-- tests/lua/unit/meta_test.lua — net.BuildMeta / net.ParseMeta 往返测试
-- ============================================================================

local T = luatest

T.describe("net.Meta", function()

    T.test("BuildMeta / ParseMeta 全字段往返", function()
        local bin = net.BuildMeta({
            mode           = MsgMode.Request,
            user_unique_id = 123456789,
            type           = 10001,
            method         = 987654321,
            sequence       = 55,
            compress_type  = CompressType.LZ4,
        })
        T.assert_eq(#bin, 30, "Meta 为 #pragma pack(1) 的 30 字节结构")
        local m = net.ParseMeta(bin)
        T.assert_type(m, "table")
        T.assert_eq(m.mode, MsgMode.Request)
        T.assert_eq(m.user_unique_id, 123456789)
        T.assert_eq(m.type, 10001)
        T.assert_eq(m.method, 987654321)
        T.assert_eq(m.sequence, 55)
        T.assert_eq(m.compress_type, CompressType.LZ4)
    end)

    T.test("空表默认值为 0", function()
        local bin = net.BuildMeta({})
        T.assert_eq(#bin, 30)
        local m = net.ParseMeta(bin)
        T.assert_eq(m.mode, 0)
        T.assert_eq(m.user_unique_id, 0)
        T.assert_eq(m.type, 0)
        T.assert_eq(m.method, 0)
        T.assert_eq(m.sequence, 0)
        T.assert_eq(m.compress_type, 0)
    end)

    T.test("所有 MsgMode 枚举可往返", function()
        for _, mode in ipairs({ MsgMode.Msg, MsgMode.Request, MsgMode.Response }) do
            local m = net.ParseMeta(net.BuildMeta({ mode = mode }))
            T.assert_eq(m.mode, mode, "mode=" .. tostring(mode))
        end
    end)

    T.test("所有 CompressType 枚举可往返", function()
        local all = {
            CompressType.None, CompressType.Gzip, CompressType.Zlib, CompressType.LZ4,
        }
        for _, ct in ipairs(all) do
            local m = net.ParseMeta(net.BuildMeta({ compress_type = ct }))
            T.assert_eq(m.compress_type, ct, "compress_type=" .. tostring(ct))
        end
    end)

    T.test("大字段值往返（64 位 uid / method / sequence）", function()
        local uid = 9007199254740991 -- 2^53 - 1，Lua double 可精确表示
        local method = 123456789012345
        local seq = 987654321098765
        local m = net.ParseMeta(net.BuildMeta({
            user_unique_id = uid,
            method         = method,
            sequence       = seq,
            type           = 4294967295,
        }))
        T.assert_eq(m.user_unique_id, uid)
        T.assert_eq(m.method, method)
        T.assert_eq(m.sequence, seq)
        T.assert_eq(m.type, 4294967295)
    end)

    T.test("忽略未知字段，部分字段缺省为 0", function()
        local m = net.ParseMeta(net.BuildMeta({
            type = 77,
            no_such_field = "ignored",
        }))
        T.assert_eq(m.type, 77)
        T.assert_eq(m.mode, 0)
        T.assert_eq(m.user_unique_id, 0)
        T.assert_eq(m.method, 0)
        T.assert_eq(m.sequence, 0)
    end)

    T.test("ParseMeta 对短数据返回默认表而不越界", function()
        -- msgpack.pack(1) 产生 1 字节 vec_uint8，可传给接受 vector<uint8_t> 的 ParseMeta
        local short = msgpack.pack(1)
        local m = net.ParseMeta(short)
        T.assert_type(m, "table")
        T.assert_eq(m.mode, 0)
        T.assert_eq(m.type, 0)
        T.assert_eq(m.user_unique_id, 0)

        local also_short = msgpack.pack(1, 2, 3)
        local m2 = net.ParseMeta(also_short)
        T.assert_eq(m2.mode, 0)
        T.assert_eq(m2.sequence, 0)
    end)

    T.test("多次 ParseMeta 互不影响", function()
        local a = net.ParseMeta(net.BuildMeta({ type = 11, sequence = 1 }))
        a.type = 999
        local b = net.ParseMeta(net.BuildMeta({ type = 11, sequence = 1 }))
        T.assert_eq(b.type, 11)
        T.assert_eq(b.sequence, 1)
    end)

end)
