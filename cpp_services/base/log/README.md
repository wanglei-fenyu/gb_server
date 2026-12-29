# 日志（log）

一句话：**全项目统一用 `gb::log::Info/Error/...` 打日志**，底层是 spdlog，支持文件轮转、
运行时改级别，以及自动给每条日志加 `tid=` 链路 ID 前缀。

## 目录里有什么

模块 `gb.base.log` 独占本目录，文件扁平放置：主接口 `log.cppm`、分片 `<模块名>-<分片>.cppm`、实现单元 `<模块名>[-<分片>].cpp`。
分片只在本模块内使用（`export module <主模块> : <分片>;`，模块内 `import :<分片>;`），外部统一 `import <主模块>;`，不直接引用分片。

| 文件 | 分片 | 作用 |
|---|---|---|
| `log.cppm`（主接口） | — | 日志核心接口（gb::log）、GbLog 初始化与日志配置解析（gb::logcfg） |
| `log-config.cppm` | `:config` | gb::logcfg 日志配置解析、路径规则与运行时级别 |
| `log-core.cppm` | `:core` | gb::log 日志函数模板与 Check |
| `log-gb_log.cppm` | `:gb_log` | GbLog 与 GbLogOptions（初始化/兼容旧接口） |
| `log-config.cpp` | — | 实现单元（`module gb.base.log;`） |
| `log-gb_log.cpp` | — | 实现单元（`module gb.base.log;`） |

## 业务代码怎么写

```cpp
import gb.base.log;

gb::log::Info(std::source_location::current(), "player {} login, ip={}", user_id, ip);
gb::log::Error(std::source_location::current(), "[Lua] timer callback error: {}", err.what());
```

fmt 风格变参，不用自己拼字符串。S2 起不再提供 `LOG_*`/`CHECK*`/`NET_LOG_*`/`NETWORK_LOG` 宏，
统一走 `gb::log::detail::Write`，因此：

- 当前线程有 trace 上下文时，消息前自动加 `tid=<id>| ` 前缀（前缀在调用线程拼好，异步 logger 不会串 trace）；
- 命名 logger（`gb::log::kLoggerName` = `multi_sink`）未初始化时回退到默认 logger，无头单元测试不会空指针崩溃；
- 调用位置由 `std::source_location::current()` 显式传入，记录文件、行号、函数名。

示例：`DbServer.cpp:403|tid=aabb...| DbServer: http request POST /api/login from 127.0.0.1`。

## 配置（`resource/config/config.yml` 的 `log:` 段）

```yaml
log:
  level: info
  dir: logs
  console: true
  async: true
  max_size_mb: 100
  max_files: 10
```

日志路径统一为 `<dir>/<service>/<service><instance>_<YYYYMMDD_HHMMSS>.log`，
比如 `logs/gateway/gateway1_20261226_173000.log`。`dir` 写相对路径时按项目根解析（C++ 由 `-r` 资源根推上一级），
`GB_LOG_ROOT` 可以覆盖根目录，`GB_LOG_STAMP` 可以指定文件名里的时间戳。
文件 pattern 是 `[%l]|时间|t:线程|%s:%#|%v`，`%s:%#` 就是源码或 Lua 脚本的文件名和行号
（Lua 侧见 `cpp_services/component/script/script-log_source.cpp`，用 Lua C API 取，关掉 `debug` 库也能拿到）。

| 属性 | 默认 | 说明 |
|---|---|---|
| `level` | `info` | `trace/debug/info/warn/warning/error/critical/off`（忽略大小写） |
| `dir` | `logs` | 日志根目录，下面按服务名建同名子目录；文件名由服务名+实例号+启动时间戳生成，拒绝路径穿越 |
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
供运行时改级别；日志段共用 `config.yml` 的 `log:`，见 [Go 服务公共层](../../../go_services/README.md)。

## 需要注意

- S2 起日志模块不再定义 `CHECK` 宏，测试代码可直接使用 Catch2 的 `CHECK`（此前为避免冲突的
  `#undef CHECK` 已移除），见 [测试手册](../../../tests/README.md)。
- 登录成功日志只记录来源 IP，**不打印含密码的请求体**。
- audit 类日志统一格式：`[Admin] op=<op> remote=<ip> result=ok|fail|bad_request`。

相关测试：`tests/unit/log/log_config_test.cpp`、`tests/unit/observability/trace_test.cpp`（`LOG_*` 前缀）。
