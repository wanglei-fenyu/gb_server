-- ============================================================================
-- tests/lua/unit/log_test.lua — log.Info / log.Warning / log.Error 冒烟测试
-- ============================================================================

local T = luatest

T.describe("log", function()

    T.test("Info / Warning / Error 可正常调用", function()
        T.assert_true(pcall(log.Info, "lua_unit_test: info message"))
        T.assert_true(pcall(log.Warning, "lua_unit_test: warning message"))
        T.assert_true(pcall(log.Error, "lua_unit_test: error message"))
    end)

    T.test("空串 / 中文 / 超长字符串不崩溃", function()
        local long_text = string.rep("长日志", 4000) -- 约 36KB UTF-8
        T.assert_true(pcall(log.Info, ""))
        T.assert_true(pcall(log.Info, "中文日志：你好，世界"))
        T.assert_true(pcall(log.Warning, long_text))
        T.assert_true(pcall(log.Error, "多行\n日志\r\n第二行"))
    end)

    T.test("连续多次输出", function()
        for i = 1, 50 do
            T.assert_true(pcall(log.Info, "batch line " .. i))
        end
    end)

end)
