# 全局定义（define）

一句话：**编译宏与平台常量的集中地**，包括平台判断、调试模式开关、命名空间宏等。
这里只有两个头文件，几乎不含业务逻辑，但很多模块的 `#if` 都依赖它。

## 目录里有什么

| 文件 | 作用 |
|---|---|
| `def.h` | 平台/编译器宏：`ENGINE_PLATFORM`、`PLATFORM_WIN32` 等，以及 `MY_DEBUG_MODE` 相关定义 |
| `define.h` | 项目通用常量与类型别名、`NAMESPACE_BEGIN` / `NAMESPACE_END` 宏 |

## 两个需要知道的点

**1. 命名空间**：项目代码统一在 `gb` 命名空间，用 `NAMESPACE_BEGIN` / `NAMESPACE_END` 宏包起来。

**2. `MY_DEBUG_MODE`**：Debug/Release 行为分叉的开关，被多处使用：

| 位置 | 用途 |
|---|---|
| `cpp_services/common/script/lua_reload.cpp` | Debug 默认 `watch=true, debug=true`；Release 默认 `watch=false, debug=false` |
| `cpp_services/common/worker/worker.cpp` | 决定 `socket.core` 从哪个构建目录加载，以及是否加载 LuaPanda 调试器 |
| `cpp_services/common/network/http/register_http.h` 等 | 调试期辅助能力 |

Lua 沙箱与热重载的配置细节见 [Lua 与热重载](../script/README.md)；
构建模式与 profile 见 [构建配置](../../../profiles/README.md)。

## 代码约定（全项目通用）

- C++23、`#pragma once`、Microsoft 风格大括号换行（自定义 clang-format）；
- 指针对齐靠左：`int* a`；缩进 4 空格、无 tab；无列宽限制；
- `BinPackParameters: false`（声明时一个参数一行）；
- 日志用 `LOG_INFO(...)` 等 fmt 风格宏，见 [日志模块](../log/README.md)；
- 错误处理：返回 `0` 成功、`-1` 失败；`CHECK` 宏只记日志不 abort。
