# 日志（log）

一句话：**全项目统一用 `LOG_INFO/LOG_ERROR/...` 打日志**，底层是 spdlog，支持文件轮转、
运行时改级别，以及自动给每条日志加 `tid=` 链路 ID 前缀。

## 目录里有什么

| 文件 | 作用 |
|---|---|
| `log.h` / `log.cpp` | `LOG_TRACE/DEBUG/INFO/WARN/ERROR/CRITI` 宏、`gb::log_detail::LogCall`、`GbLog::Init` |
| `log_config.h` / `log_config.cpp` | 解析 `<log>` 配置、级别名转换、运行时 `SetRuntimeLevel` |
| `net_log_help.h` | 网络层日志辅助 |

## 业务代码怎么写

```cpp
LOG_INFO("player {} login, ip={}", user_id, ip);
LOG_ERROR("[Lua] timer callback error: {}", err.what());
```

fmt 风格变参，不用自己拼字符串。所有宏都走 `GB_LOG_CALL`，因此：

- 当前线程有 trace 上下文时，消息前自动加 `tid=<id>| ` 前缀（前缀在调用线程拼好，异步 logger 不会串 trace）；
- 命名 logger（`gb_log`）未初始化时回退到默认 logger，无头单元测试不会空指针崩溃。

示例：`DbServer.cpp:403|tid=aabb...| DbServer: http request POST /api/login from 127.0.0.1`。

## 配置（`res/config/config.yml` 的 `log:` 段）

```yaml
log:/n  level: info
  dir: log4
  console: true
  async: true
  max_size_mb: 100
  max_files: 10
```

| 属性 | 默认 | 说明 |
|---|---|---|
| `level` | `info` | `trace/debug/info/warn/warning/error/critical/off`（忽略大小写） |
| `dir` / `file` | `log4` / `<app>.log` | 按 APP_TYPE 命名：`login.log`/`gateway.log`/`game.log`/`db.log`；拒绝路径穿越 |
| `console` | `true` | 是否同时输出到控制台 |
| `async` | `true` | 异步 logger |
| `max_size_mb` | `100` | 单文件轮转大小 |
| `max_files` | `10` | 保留份数 |

`GbLog::Init(const GbLogOptions&)` 用 `rotating_file_sink` 轮转并自动创建目录；坏 YAML / 缺 `${KEY}`、
非法级别/布尔/大小、路径穿越都会在启动阶段记录 `log_cfg_error_` 并让 `ServerApp::OnInit` fail-fast。

## 运行时改级别（不用重启）

```bash
curl -X POST http://127.0.0.1:30400/admin/log/level \
  -H "Authorization: Bearer $GB_ADMIN_TOKEN" -H "Content-Type: application/json" \
  -d '{"level":"debug"}'
```

也支持 `?level=debug`；非法级别返回 400。接口清单见 [可观测模块](../observability/README.md)。

Go 服务在 `go_http` 端口提供同名 `GET/POST /admin/log/level`（同一 Bearer token）：
`internal/common/logging` 用 zap + lumberjack 按大小轮转、异步刷盘，并持有 `AtomicLevel`
供运行时改级别；日志段共用 `config.yml` 的 `log:`，见 [Go 服务公共层](../../go_services/README.md)。

## 需要注意

- `CHECK` 宏与 Catch2 的 `CHECK` 同名冲突：测试代码必须先 `#include "common/test_common.h"`
  （它先引入 Catch2 再引入项目头），见 [测试手册](../../tests/README.md)。
- 登录成功日志只记录来源 IP，**不打印含密码的请求体**。
- audit 类日志统一格式：`[Admin] op=<op> remote=<ip> result=ok|fail|bad_request`。

相关测试：`tests/unit/log_config_test.cpp`、`tests/unit/trace_test.cpp`（`LOG_*` 前缀）。
