# 全局定义（define）

一句话：**平台/编译期常量的集中地**，以及网络通用枚举与资源计数器模板。
本目录只有 `gb.base.define` 一个模块（协程挂起握手已独立为 `base/handoff/`，protobuf 前向声明已独立为 `base/proto_fwd/`）。

## 目录里有什么

模块 `gb.base.define` 独占本目录，文件扁平放置：主接口 `define.cppm`、分片 `<模块名>-<分片>.cppm`、实现单元 `<模块名>[-<分片>].cpp`。
分片只在本模块内使用（`export module <主模块> : <分片>;`，模块内 `import :<分片>;`），外部统一 `import <主模块>;`，不直接引用分片。

| 文件 | 分片 | 作用 |
|---|---|---|
| `define.cppm`（主接口） | — | 网络通用枚举/连接标识、资源计数器与基础常量 |
| `define-constants.cppm` | `:constants` | 时间类型别名与调试开关/固定宽度整数别名 |
| `define-net.cppm` | `:net` | 网络通用枚举、连接标识与错误码 |
| `define-resource_counter.cppm` | `:resource_counter` | 资源计数器标签与类型化原子计数模板 |

## 两个需要知道的点

**1. 命名空间**：项目代码统一在 `gb` 命名空间，直接使用 `namespace gb { ... }`。

**2. `gb::kMyDebugMode`**：Debug/Release 行为分叉的编译期常量，被多处使用：

| 位置 | 用途 |
|---|---|
| `cpp_services/runtime/worker/worker-lua_reload.cpp` | Debug 默认 `watch=true, debug=true`；Release 默认 `watch=false, debug=false` |
| `cpp_services/runtime/worker/worker-core.cpp` | 决定 `socket.core` 从哪个构建目录加载，以及是否加载 LuaPanda 调试器 |

Lua 沙箱与热重载的配置细节见 [Lua 与热重载](../../component/script/README.md)；
构建模式与 profile 见 [构建配置](../../../profiles/README.md)。

## 代码约定（全项目通用）

- C++23、`#pragma once`、Microsoft 风格大括号换行（自定义 clang-format）；
- 指针对齐靠左：`int* a`；缩进 4 空格、无 tab；无列宽限制；
- `BinPackParameters: false`（声明时一个参数一行）；
- 日志用 `gb::log::Info(std::source_location::current(), ...)` 等 fmt 风格函数模板，见 [日志模块](../log/README.md)；
- 错误处理：返回 `0` 成功、`-1` 失败；`gb::log::Check` / `netlog::check` 只记日志不 abort。
