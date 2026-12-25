# 定时器（timer）

一句话：**在 Worker 线程里按帧驱动定时任务**，分"稳定时钟（计时用）"和"系统时钟（按日历时间）"两种，
并给每个定时器打了"归属标签"，让 Lua 热重载能精准清理旧脚本创建的定时器。

## 目录里有什么

| 文件 | 作用 |
|---|---|
| `timer.h` / `timer.cpp` | `Timer` 基类，以及 `SteadyTimer`（steady_clock）、`SystemTimer`（system_clock）；含 `owner_` 归属标签 |
| `timer_manager.h` / `timer_manager.cpp` | 注册、取消、`Update()` 帧驱动、按归属批量取消 |
| `register_timer.cpp` | Lua 绑定：`timer.Register(ms, callback, loop)` / `timer.RegisterSystem` / `timer.UnRegister` |

## 怎么用（C++ 侧）

```cpp
int64_t id = timer_mgr->RegisterTimer(1000, [] { /* 每 1000ms */ }, true);
timer_mgr->RegisterSystemTimer(60'000, [] { /* 系统时钟 */ }, false);
timer_mgr->UnRegisterTimer(id);
```

每帧由 `TimerManager::Update()` 驱动；关闭期间（`shutting_down_`）拒绝新注册并返回 -1。
回调执行加了 `try/catch`，**单个回调抛异常不会影响整轮其他定时器**。

## Lua 侧

```lua
local id = timer.Register(1000, function(timer_id)
    log.Info("tick")
end, true)   -- true = 循环
timer.UnRegister(id)
```

`register_timer.cpp` 会自动把 `worker->GetLuaGeneration()` 作为 `owner` 传进去，
所以业务脚本不需要关心归属标签。

## 归属标签（热重载的关键）

| 能力 | 说明 |
|---|---|
| `Timer::Owner()` | 0 = C++ 侧定时器；非 0 = 某一代 Lua 脚本 |
| `RegisterTimer(..., owner)` / `RegisterSystemTimer(..., owner)` | 注册时打标签 |
| `UnRegisterTimersByOwner(owner)` | 取消该代全部定时器；**`owner=0` 永不批量清理**，保护 C++ 定时器 |

Lua 热重载切换时，新 `main.lua` 会重新注册自己的定时器，框架随后调用
`UnRegisterTimersByOwner(旧脚本代)` 清理旧回调——否则旧回调会指向已销毁的 `lua_State` 直接崩溃。
实测沙箱模式下旧脚本代 60 秒定时器在重载时被 `cancelled_old_timers=1` 取消且未触发。
详见 [Lua 与热重载](../script/README.md)。

## 相关测试

`tests/unit/timer_test.cpp`：一次性/循环/系统定时器、到期顺序、回调异常隔离、关闭拒绝注册、
按 owner 清理（只清指定代、C++ 侧与另一代不受影响）。
