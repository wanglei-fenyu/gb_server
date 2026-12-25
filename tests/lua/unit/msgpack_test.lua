-- ============================================================================
-- tests/lua/unit/msgpack_test.lua — Lua msgpack 绑定往返测试
-- ============================================================================

local T = luatest
local module = { name = "msgpack" }

T.describe(module.name, function()

    T.test("pack/unpack 基本整数", function()
        local values = {
            0, 1, -1, 127, 128, 255, 256, 65535, 65536,
            2147483647, -2147483648,
            1099511627776, -1099511627776,        -- ±2^40
            9007199254740991, -9007199254740991,  -- ±(2^53-1)
        }
        for _, v in ipairs(values) do
            local bin = msgpack.pack(v)
            T.assert_true(#bin > 0, "pack(" .. tostring(v) .. ") 应产生非空数据")
            local got = msgpack.unpack(bin)
            T.assert_eq(got, v, "整数往返不匹配: " .. tostring(v))
        end
    end)

    T.test("pack/unpack 浮点数", function()
        local values = { 0.0, 0.5, -0.5, 3.141592653589793, 1e100, -1e-100, 2.5 }
        for _, v in ipairs(values) do
            local bin = msgpack.pack(v)
            local got = msgpack.unpack(bin)
            T.assert_type(got, "number")
            T.assert_eq(got, v, "浮点往返不匹配: " .. tostring(v))
        end
    end)

    T.test("pack/unpack 字符串", function()
        local cases = {
            "", "hello", "中文 UTF-8 文本", "a\0b\0c",
            string.rep("x", 31), string.rep("y", 32),
            string.rep("z", 255), string.rep("w", 256),
            string.rep("L", 70000),
        }
        for i, s in ipairs(cases) do
            local bin = msgpack.pack(s)
            local got = msgpack.unpack(bin)
            T.assert_type(got, "string", "case " .. i)
            T.assert_eq(#got, #s, "case " .. i .. " 长度不匹配")
            T.assert_true(got == s, "case " .. i .. " 内容不匹配")
        end
    end)

    T.test("pack/unpack 布尔", function()
        T.assert_eq(msgpack.unpack(msgpack.pack(true)), true)
        T.assert_eq(msgpack.unpack(msgpack.pack(false)), false)
    end)

    T.test("pack/unpack 多参数保持顺序", function()
        local bin = msgpack.pack(19, "aaa", 100, true, false, 3.5, "tail")
        local got = table.pack(msgpack.unpack(bin))
        T.assert_eq(got.n, 7)
        T.assert_eq(got[1], 19)
        T.assert_eq(got[2], "aaa")
        T.assert_eq(got[3], 100)
        T.assert_eq(got[4], true)
        T.assert_eq(got[5], false)
        T.assert_eq(got[6], 3.5)
        T.assert_eq(got[7], "tail")
    end)

    T.test("pack/unpack 大量参数（20 个）", function()
        local args = {}
        for i = 1, 20 do
            args[i] = "v" .. i
        end
        local got = table.pack(msgpack.unpack(msgpack.pack(table.unpack(args))))
        T.assert_eq(got.n, 20)
        for i = 1, 20 do
            T.assert_eq(got[i], "v" .. i, "第 " .. i .. " 个参数")
        end
    end)

    T.test("pack/unpack 表（map/array/嵌套）", function()
        local bin = msgpack.pack({ name = "gb", level = 7, active = true })
        local t = msgpack.unpack(bin)
        T.assert_type(t, "table")
        T.assert_eq(t.name, "gb")
        T.assert_eq(t.level, 7)
        T.assert_eq(t.active, true)

        local arr_bin = msgpack.pack({ 10, 20, 30 })
        local arr = msgpack.unpack(arr_bin)
        T.assert_type(arr, "table")
        T.assert_eq(#arr, 3)
        T.assert_eq(arr[1], 10)
        T.assert_eq(arr[2], 20)
        T.assert_eq(arr[3], 30)

        local nested = {
            list = { 1, 2, { k = "v" } },
            meta = { count = 2, flag = false },
            text = "嵌套",
        }
        local nt = msgpack.unpack(msgpack.pack(nested))
        T.assert_eq(nt, nested, "嵌套表往返不匹配")
    end)

    T.test("pack 结果可再次 unpack（多次独立调用）", function()
        local bin = msgpack.pack("k", 123)
        local a1, b1 = msgpack.unpack(bin)
        local a2, b2 = msgpack.unpack(bin)
        T.assert_eq(a1, "k")
        T.assert_eq(b1, 123)
        T.assert_eq(a2, "k")
        T.assert_eq(b2, 123)
    end)

end)

return module
