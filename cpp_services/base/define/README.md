# 全局定义（define）

一句话：**平台/编译期常量的集中地**，以及网络通用枚举与资源计数器模板。
这里只有两个头文件，几乎不含业务逻辑。

## 目录里有什么

| 文件 | 作用 |
|---|---|
| `def.h` | 平台判断与编译期常量：`ENGINE_PLATFORM`、`PLATFORM_WIN32`、`gb::kMyDebugMode`（原 `MY_DEBUG_MODE`） |
| `define.h` | 网络通用枚举/连接标识（`NET_TYPE`、`CONNECT_TYPE`、`ConnectId`、`NET_ErrorCode` 等）与 `gb::ResourceCounter<tag>()` 资源计数器模板 |

S2 起两个头文件都不再定义函数式宏、也不再引入 asio 头：

- asio 类型别名（`Asio`/`IoService`/`Socket`/`Endpoint` 等）迁至 `network/asio_def.h`；
- 日志改为 `log/log.h` 的函数模板（`gb::log::Info(std::source_location::current(), ...)`），网络轻量日志为 `netlog::info(...)`；
- `NAMESPACE_BEGIN/END` 直接写 `namespace`；`NON_COPYABLE(T)` 在类内显式 `= delete`；
- `RESOURCE_COUNTER_INC(X)` 改为 `gb::ResourceCounterInc<gb::resource_tag::X>()`（`DEC`/`Get` 同理）。

## 两个需要知道的点

**1. 命名空间**：项目代码统一在 `gb` 命名空间，直接使用 `namespace gb { ... }`。

**2. `gb::kMyDebugMode`**：Debug/Release 行为分叉的编译期常量，被多处使用：

| 位置 | 用途 |
|---|---|
| `cpp_services/runtime/worker/lua_reload.cpp` | Debug 默认 `watch=true, debug=true`；Release 默认 `watch=false, debug=false` |
| `cpp_services/runtime/worker/worker.cpp` | 决定 `socket.core` 从哪个构建目录加载，以及是否加载 LuaPanda 调试器 |

Lua 沙箱与热重载的配置细节见 [Lua 与热重载](../script/README.md)；
构建模式与 profile 见 [构建配置](../../../profiles/README.md)。

## 代码约定（全项目通用）

- C++23、`#pragma once`、Microsoft 风格大括号换行（自定义 clang-format）；
- 指针对齐靠左：`int* a`；缩进 4 空格、无 tab；无列宽限制；
- `BinPackParameters: false`（声明时一个参数一行）；
- 日志用 `gb::log::Info(std::source_location::current(), ...)` 等 fmt 风格函数模板，见 [日志模块](../log/README.md)；
- 错误处理：返回 `0` 成功、`-1` 失败；`gb::log::Check` / `netlog::check` 只记日志不 abort。
