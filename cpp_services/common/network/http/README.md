# HTTP 与 JSON 模块（network/http）

一句话：**服务器对外提供 HTTP 接口、对外发起 HTTP 调用，以及把 HTTP 路由交给 Lua 脚本处理**，都在这个目录。
JSON 应答统一用 glaze 生成，不再手工拼字符串。

## 目录里有什么

| 文件 | 作用 |
|---|---|
| `server_http.hpp` / `server_https.hpp` | HTTP / HTTPS 服务端（基于 Asio 的 Simple-Web-Server 风格实现） |
| `client_http.hpp` / `client_https.hpp` | HTTP / HTTPS 客户端 |
| `crypto.hpp` / `utility.hpp` / `status_code.hpp` | TLS、URL/头工具、状态码 |
| `json_response.h` | **统一 JSON 应答**：`ApiResponse` / `DataResponse<T>` / `EmptyData` / `ToJson` / `SendJson` |
| `register_http.h` / `register_http.cpp` | Lua 绑定：`http.Get/Post` 等路由注册，把请求派发到 Worker 线程执行 Lua handler |
| `http_coro.h` | 协程风格 HTTP 客户端辅助 |

上层使用方：`cpp_services/server/db_server/`（认证接口）、`cpp_services/common/observability/admin_server.cpp`（管理面）。
整体网络分层见 [上层网络模块说明](../README.md)。

## 1. JSON 应答：不要手拼字符串

不要手拼 JSON 字符串（引号、反斜杠、中文、换行很容易拼出非法 JSON），统一用 `cpp_services/common/network/http/json_response.h`：

```cpp
#include "network/http/json_response.h"

// 简单应答 {"code":0,"msg":"ok"}
gb::http::SendJson(res, StatusCode::success_ok, gb::http::ApiResponse{0, "ok"});

// 带数据的应答 {"code":0,"msg":"ok","data":{...}}
struct MyData { std::string gateway; std::string token; int64_t expires_in; };
gb::http::SendJson(res, StatusCode::success_ok,
                   gb::http::DataResponse<MyData>{0, "ok", {gw, tok, ttl}});
```

| 类型 | 输出 |
|---|---|
| `ApiResponse{code, msg}` | `{"code":0,"msg":"ok"}` |
| `DataResponse<T>{code, msg, data}` | `{"code":0,"msg":"ok","data":...}` |
| `EmptyData` | `{}`（不需要返回数据时） |

- `ToJson<T>()` 调 `glz::write_json`，转义由 glaze 保证；万一序列化失败返回兜底错误体，保证响应仍是合法 JSON。
- `SendJson` 统一设置 `Content-Type: application/json` 并 `send()`。
- **新 DTO 结构体必须定义在全局命名空间**（glaze 反射宏放在匿名命名空间会被 MSVC 判 C7631）。
- db_server 的请求体解析 `ParseJsonBody<T>` 同样走 glaze：只接受 JSON、请求体 ≤ 8 KiB，
  不再支持 query string 传用户名密码。

## 2. trace_id 头：请求链路自动串联

HTTP 是 trace_id 的主要入口和出口，逻辑在 `server_http.hpp` / `client_http.hpp`：

| 时机 | 行为 |
|---|---|
| 请求进来 | 读 `X-Trace-Id`（头名大小写不敏感）；合法就归一化成小写沿用，非法或缺失就重新生成 32 位 hex |
| handler 执行期间 | 建立 `ScopedTrace`，整个处理过程的所有 `LOG_*` 都自动带 `tid=<id>` 前缀 |
| 响应写回 | `Response::write_header` 自动回写 `X-Trace-Id`；handler 自己已写过就不重复 |
| 对外发起调用 | `client_http.hpp` 的 `build_request` 在当前线程有上下文且未显式指定时自动附带该头 |
| 交给 Lua 处理 | `register_http.h` 把 `req->trace_id()` 随 lambda 传入 Worker，并在 Worker 内还原上下文 |

所以跨服务调用时不用手动传 ID，客户端会自动带上；日志里搜 `tid=` 就能把一次请求的所有日志串起来。
实现细节见 [可观测模块 trace_id 章节](../../observability/README.md)。

## 3. Lua HTTP 桥

`register_http.h/.cpp` 让 Lua 脚本能注册 HTTP 路由。请求到达后**投递到 Worker 线程**执行 Lua handler
（不占 IO 线程），并在 Worker 内还原 trace 上下文。注册项在 Lua 热重载时会随新入口脚本（默认 `server/<service>/main.lua`）重新注册，
见 [Lua 与热重载](../../script/README.md)。

## 4. admin 管理面也用这套

`cpp_services/common/observability/admin_server.cpp` 基于 `server_http.hpp` 提供 `/healthz`、`/metrics`、
`/admin/lua/reload` 等端点。除了三个探针外都要 `Authorization: Bearer <GB_ADMIN_TOKEN>`。
端点清单见 [可观测模块](../../observability/README.md)，运维用法见 [运维手册](../../../../docs/operations/README.md)。

## 5. 相关测试

| 文件 | 覆盖 |
|---|---|
| `tests/unit/network/json_response_test.cpp` | `ToJson` / `ApiResponse` / `DataResponse` 字段顺序；含引号、反斜杠、换行的字符串经 glaze 转义后可反解 |
| `tests/unit/observability/trace_test.cpp` | 真实回环 HTTP：请求头归一化继承、缺省自动生成、非法头忽略、响应头回写、Client 自动附带 |
| `tests/unit/observability/admin_server_test.cpp` | 探针、Bearer 401/200、`/metrics`、`/version`、运行时改日志级别 |

## 常见疑问

- **为什么响应里多了个 `X-Trace-Id`？** 框架自动回写，方便调用方拿 ID 查日志，可忽略。
- **能返回自定义 JSON 吗？** 可以，定义自己的结构体（全局命名空间）后用 `gb::http::SendJson`；不要手拼字符串。
- **`ParseJsonBody` 为什么拒了我的请求？** 只接受 `Content-Type: application/json` 的请求体，且 ≤ 8 KiB；
  用户名密码不允许放在 query string 里。
