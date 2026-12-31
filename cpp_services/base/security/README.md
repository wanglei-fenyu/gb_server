# 安全模块（security）

一句话：**口令不落仓库、密码用 Argon2id、会话 token 只存哈希、登录注册有限流、admin 管理面带 Bearer 鉴权**。

相关代码：`cpp_services/base/security/`（`password_hasher`、`token`、`rate_limiter`、`crypto_util`、`credentials`）、
`cpp_services/base/config/config-value.cppm`、`cpp_services/server/db/core/`（`auth_service.cppm`）、`cpp_services/server/db/app/`（`nats_handlers/nats_handlers.cppm`、`application/application-server.cpp` HTTP）、`cpp_services/runtime/admin/`（`admin-server.cpp`）。

## 目录里有什么

模块 `gb.base.security` 独占本目录，文件扁平放置：主接口 `security.cppm`、分片 `<模块名>-<分片>.cppm`、实现单元 `<模块名>[-<分片>].cpp`。
分片只在本模块内使用（`export module <主模块> : <分片>;`，模块内 `import :<分片>;`），外部统一 `import <主模块>;`，不直接引用分片。

| 文件 | 分片 | 作用 |
|---|---|---|
| `security.cppm`（主接口） | — | 账号校验、OpenSSL 基础工具、密码哈希、限流与会话 token |
| `security-credentials.cppm` | `:credentials` | 账号与密码格式校验 |
| `security-crypto_util.cppm` | `:crypto_util` | 随机字节/SHA-256/十六进制/常量时间比较 |
| `security-password_hasher.cppm` | `:password_hasher` | Argon2id 密码哈希与校验（不再兼容历史 MD5） |
| `security-rate_limiter.cppm` | `:rate_limiter` | 进程内固定窗口限流器 |
| `security-token.cppm` | `:token` | 会话 token 生成与存储哈希 |
| `security-credentials.cpp` | — | 实现单元（`module gb.base.security;`） |
| `security-crypto_util.cpp` | — | 实现单元（`module gb.base.security;`） |
| `security-password_hasher.cpp` | — | 实现单元（`module gb.base.security;`） |
| `security-rate_limiter.cpp` | — | 实现单元（`module gb.base.security;`） |
| `security-token.cpp` | — | 实现单元（`module gb.base.security;`） |

## 1. 密钥放哪里

- 口令、IP、token 一律放 `resource/config/.env`（不入库），`config.yml` 里用 `${GB_PG_PASSWORD}` / `${GB_REDIS_PASSWORD}` / `${GB_ADMIN_TOKEN}` 引用。
  首次生成用 `tools/init_env.sh`（见 [配置说明](../../../resource/config/README.md)）。
- 证书私钥 `resource/ssl/` 被 `.gitignore` 忽略；开发/测试证书用 `tools/gen_dev_certs.sh`（Windows `gen_dev_certs.bat`）重新生成，说明见 [resource/ssl/README.md](../../../resource/ssl/README.md)。
- 历史上进入过 Git 的旧口令/旧证书需要人工轮换（`tests/lua/legacy/` 的历史脚本已改为读 `GB_*` 环境变量）。

### 注入语法（`cpp_services/base/config/config-value.cppm`）

```cpp
gb::config::ResolveValue(raw);   // env:VAR / file:PATH / 字面量
gb::config::ResolveSecret(raw);  // 同上，但结果为空视为失败
```

| 写法 | 行为 |
|---|---|
| `env:GB_PG_PASSWORD` | 读环境变量；未设置或空串失败 |
| `file:/run/secrets/pg_password` | 读文件内容，去掉尾部 `\r` / `\n` |
| 其它 | 当字面量（只用于非敏感项） |

适用项：`<pgsql><password>`、`<redis><password>`、`<admin><token>`。
校验规则：PG 必须有口令；Redis 非回环（`127.0.0.1` / `localhost` / `::1`）必须有口令；admin token 至少 16 字符。不满足直接启动失败。

## 2. 密码存的是 Argon2id

`cpp_services/base/security/password_hasher.*`（依赖 `argon2/20190702`）：

| 项 | 值 |
|---|---|
| 参数 | m = 19456 KiB (19 MiB)、t = 2、p = 1、salt 16 字节、hash 32 字节 |
| 存储格式 | PHC 字符串 `$argon2id$v=19$m=19456,t=2,p=1$<salt-b64>$<hash-b64>` |
| 校验 | `Verify(password, stored, out_needs_rehash)`；`IsArgon2id(stored)` 判前缀 |
| 兼容旧 MD5 | **已移除**：只接受 Argon2id PHC；历史 64 位无盐 MD5 等格式一律校验失败（测试工程无历史账号，避免保留弱哈希兼容扩大离线爆破面） |
| 抗枚举 | `DummyHash(password)` 对不存在的用户也做一次等耗时校验，避免靠响应时间猜账号是否存在 |

用户名规则：3..32 位 `[A-Za-z0-9_]`；密码 8..128 字节、不含控制字符。
通用工具 `crypto_util.*`：`RandomBytes`、`RandomHex`、`Sha256Hex`、`ConstantTimeEquals`、`IsLowerHex`。

## 3. 会话 token

`cpp_services/base/security/token.*`：

- 生成：32 字节随机数 → 64 位小写 hex。
- Redis 只存 `SHA-256(token)`，不存明文：

  | Redis 键 | 值 | TTL |
  |---|---|---|
  | `session:<sha256(token)>` | `username` | `<session><ttl_sec>`（默认 86400 秒，允许 60..2592000） |
  | `session_user:<username>` | 当前有效 token 的 SHA-256 | 同上 |

- 顶号：同一用户再登录会覆盖 `session_user:<username>`，旧 token 立刻校验失败。
- 注销：删掉这两个键，幂等，重复注销也返回成功。

## 4. 登录 / 注册限流

`FixedWindowLimiter`（内部互斥锁，可跨 HTTP/NATS 线程共享；有界 `max_keys`，时钟可注入；满表时先清理过期窗口，仍满则**拒绝新 key**而不清空已有计数）：

| 接口 | 维度 | 限制 |
|---|---|---|
| `POST /api/login` | 来源 IP | 30 次 / 分钟 |
| `POST /api/login` | 用户名 | 10 次 / 分钟 |
| `POST /api/register` | 来源 IP | 10 次 / 分钟 |

超限返回 `429`（Go 入口 `{"code":1,"msg":"too many requests, please retry later"}`；C++ 兜底口为 `too many requests`），C++ 侧计入 `gb_auth_rate_limited_total`。

Go `login-server` 主入口同样做了进程内固定窗口限流：登录=来源 IP 30 次/分钟 + 用户名 10 次/分钟，注册=来源 IP 10 次/分钟；只使用 TCP 对端地址，不信任 `X-Forwarded-For`（无代理配置时不可伪造）；多实例部署下每实例独立额度，db 侧仍是权威校验方。

## 5. 认证接口在哪

两条入口共用同一套密码/token 逻辑：

- **Go `login-server`（对外主入口）**：`POST /api/register`、`POST /api/login` 走 NATS 调 `db_server`
  （`auth.register` / `auth.login` / `player.route.pick`），再由 game 记录玩家、选同组 gateway。
  详见 [Go 服务手册](../../../go_services/README.md)。
- **`db_server` 自带 HTTP（`APP_DB` 的 http 端口，实例 1 为 20100）**：同样四个接口，直接调试/兜底用。
  请求体**只接受 JSON 且 ≤ 8 KiB**，不支持 query string 传参：

| 接口 | 请求体 | 成功响应 | 失败 |
|---|---|---|---|
| `POST /api/register` | `{"username","password"}` | `{"code":0,"msg":"ok"}` | 非法 400；已存在 409 |
| `POST /api/login` | `{"username","password"}` | `{"code":0,"msg":"ok","data":{"gateway","token","expires_in"}}` | 统一 401 `invalid credentials` |
| `POST /api/session/verify` | `{"token"}` | `{"username","gateway"}` | 401 `invalid session` |
| `POST /api/logout` | `{"token"}` | `{"code":0,"msg":"ok"}` | 幂等 |

```bash
curl -s -X POST http://127.0.0.1:20100/api/login \
  -H 'Content-Type: application/json' -d '{"username":"alice","password":"correct-horse-8"}'
```

- 登录日志只打来源 IP，不打印密码。
- 认证指标：`gb_auth_login_success_total`、`gb_auth_login_failed_total`、`gb_auth_register_total`、
  `gb_auth_session_issued_total`、`gb_auth_rate_limited_total`（清单见 [可观测模块](../observability/README.md)）。

> ⚠️ 现状：`gateway_server` 还没有在连接握手时调用 `/api/session/verify`——它按客户端消息里的 `player_id`
> 向共享花名册（`player.route.get`）查落点后绑定会话。也就是说 **token 校验目前不是网关的强制门槛**，
> 这是待补的功能，不是 bug；接鉴权时在 `GatewayHandlers` 首包绑定前调用即可。

## 6. admin 管理面鉴权

- token 来自 `<admin><token>`（`env:GB_ADMIN_TOKEN`，≥ 16 字符），只在内存持有，不写日志。
- 除 `/healthz`、`/livez`、`/readyz` 外都要 `Authorization: Bearer <token>`，常量时间比较，失败 401 + `WWW-Authenticate`。
- Go 服务的 `/metrics`、`/admin/log/level` 用同一个 token。
- 审计日志：`[Admin] op=<op> remote=<ip> result=ok|fail|bad_request`（改日志级别、Lua reload/rollback 等）。

## 7. 相关测试

| 文件 | 覆盖 |
|---|---|
| `tests/unit/security/password_hasher_test.cpp` | Argon2id 往返、PHC 前缀、旧参数 Argon2id `OkNeedsRehash`、历史 MD5 被拒绝、`DummyHash`、用户名/密码规则 |
| `tests/unit/security/session_token_test.cpp` | token 生成格式、SHA-256 哈希、格式校验、常量时间比较 |
| `tests/unit/security/rate_limiter_test.cpp` | 固定窗口计数、过期重置、key 上限、非法参数 |
| `tests/unit/config/config_value_test.cpp` | `env:` / `file:` / 字面量解析、空值拒绝、文件尾部换行 |
| `tests/unit/observability/admin_config_test.cpp` | token 缺失/过短、admin 开关、配置校验 |
| `tests/unit/observability/admin_server_test.cpp` | 探针、Bearer 401/200、`/version`、日志级别修改 |
| `tests/lua/unit/config_validation_test.lua` | Lua 侧 Redis/PG 配置校验 |
