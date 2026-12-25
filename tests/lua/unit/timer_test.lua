-- ============================================================================
-- tests/lua/unit/timer_test.lua — timer.Register / UnRegister / RegisterSystem
-- ============================================================================

local T = luatest

T.describe("timer", function()

    T.test("一次性定时器触发且仅触发一次", function()
        local fired = 0
        local cb_id = nil
        local id = timer.Register(20, function(tid)
            fired = fired + 1
            cb_id = tid
        end, false)

        T.assert_true(id > 0, "Register 应返回正整数 timer id")
        T.wait_until(function() return fired >= 1 end, 2000, "one-shot timer 未触发")
        T.assert_eq(fired, 1)
        T.assert_eq(cb_id, id, "回调参数应为注册返回的 timer id")

        T.sleep(80)
        T.assert_eq(fired, 1, "一次性定时器不应重复触发")
    end)

    T.test("循环定时器多次触发并在取消后停止", function()
        local count = 0
        local id = timer.Register(15, function(tid)
            count = count + 1
            if count >= 3 then
                timer.UnRegister(tid)
            end
        end, true)
        T.assert_true(id > 0)

        T.wait_until(function() return count >= 3 end, 2000, "loop timer 未触发 3 次")
        T.sleep(80)
        T.assert_eq(count, 3, "取消后不应继续触发")
    end)

    T.test("触发前取消：回调永不执行", function()
        local fired = false
        local id = timer.Register(80, function()
            fired = true
        end, false)
        T.assert_true(id > 0)
        timer.UnRegister(id)
        T.sleep(160)
        T.assert_false(fired, "已取消的定时器不应触发")
    end)

    T.test("取消不存在的 timer id 不崩溃", function()
        timer.UnRegister(999999999)
        timer.UnRegister(-1)
        T.sleep(10)
    end)

    T.test("多次取消同一 timer 幂等", function()
        local fired = false
        local id = timer.Register(60, function() fired = true end, false)
        timer.UnRegister(id)
        timer.UnRegister(id)
        T.sleep(120)
        T.assert_false(fired)
    end)

    T.test("多个定时器按到期顺序触发", function()
        local order = {}
        local done = false
        timer.Register(160, function() order[#order + 1] = 2; if #order == 2 then done = true end end, false)
        timer.Register(20, function() order[#order + 1] = 1; if #order == 2 then done = true end end, false)
        T.wait_until(function() return done end, 2000, "定时器未全部触发")
        T.assert_eq(order, { 1, 2 })
    end)

    T.test("RegisterSystem 定时器可触发", function()
        local fired = false
        local id = timer.RegisterSystem(20, function() fired = true end, false)
        T.assert_true(id > 0)
        T.wait_until(function() return fired end, 2000, "system timer 未触发")
        T.assert_true(fired)
    end)

    T.test("回调抛异常不影响后续定时器", function()
        local after_fired = false
        timer.Register(10, function()
            error("intentional timer callback error")
        end, false)
        timer.Register(40, function()
            after_fired = true
        end, false)
        T.wait_until(function() return after_fired end, 2000, "异常后的定时器未触发")
        T.assert_true(after_fired)
    end)

end)
