# 安全模块（security）

覆盖凭据/证书管理、密钥注入、密码存储、会话 token、登录限流与 admin 鉴权。相关源码在
`src/security/`、`src/misc/config_value.*`、`server/db_server/`、`src/observability/admin_*`。

## 1. 凭据与证书出库

- 仓库不再保存明文口令：
  - 口令/IP/token 统一放 `res/config/.env`（不入库），`config.yml` 用 `${GB_PG_PASSWORD}` / `${GB_REDIS_PASSWORD}` 等引用；
  - `res/ssl/` 下 9 个证书/私钥文件已 `git rm --cached`（本地保留），并被 `.gitignore` 忽略
    （`*.key/*.crt/*.csr/*.srl/*.pem`、`*.p12/*.pfx`）。
- 开发/测试证书用脚本重新生成：

  ```bash
  tools/gen_dev_certs.sh          # 或 Windows: tools\gen_dev_certs.bat
  ```

  生成 CA + server + client（SAN 含 `localhost/127.0.0.1`，扩展 `basicConstraints/keyUsage/EKU`，默认 825 天），说明见 [res/ssl/README.md](../../res/ssl/README.md)。生产证书由部署系统注入。
- **遗留动作**：旧口令 `fengyu` 与旧证书曾进入 Git 历史，需要人工轮换；`script/` 中已无写死口令（历史测试脚本归档到 `tests/lua/legacy/` 并改为读取 `GB_*` 环境变量，旧 `test/` 目录已删除）。

## 2. 密钥注入（`src/misc/config_value.h`）

```cpp
gb::config::ResolveValue(raw);   // 支持 env:VAR / file:PATH / 字面量
gb::config::ResolveSecret(raw);  // 同上，但解析结果为空时视为失败
```

| 写法 | 行为 |
|---|---|
| `env:GB_PG_PASSWORD` | 读取环境变量；未设置/空串失败 |
| `file:/run/secrets/pg_password` | 读取文件内容并去掉尾部 `\r`/`\n` |
| 其它 | 按字面量使用（仅用于非敏感配置；口令类配置建议一律 `env:`/`file:`） |

适用配置项：`<pgsql><password>`、`<redis><password>`、`<admin><token>`。
校验规则：PG 必须配置口令；Redis 非回环（`127.0.0.1`/`localhost`/`::1`）必须配置口令；admin token 至少 16 字符。启动阶段校验失败直接退出码 1。

## 3. 密码存储：Argon2id

源码 `src/security/password_hasher.*`（依赖 `argon2/20190702`，`conanfile.py` 已加入并链接 `argon2::argon2`）。

| 项 | 值 |
|---|---|
| 参数 | m = 19456 KiB (19 MiB)、t = 2、p = 1、salt 16 字节、hash 32 字节 |
| 存储格式 | PHC 字符串 `$argon2id$v=19$m=19456,t=2,p=1$<salt-b64>$<hash-b64>` |
| 校验接口 | `Verify(password, stored, out_needs_rehash)`；`IsArgon2id(stored)` 判定前缀 |
| 兼容旧哈希 | 历史 `to_string(MD5Hash64(pwd))` 仍可验证，返回 `OkNeedsRehash`，登录成功后异步 `UPDATE users SET password=$1` **渐进升级**为 Argon2id |
| 抗枚举 | `DummyHash(password)` 对未知用户也执行一次等耗时校验，避免响应时间泄露用户是否存在 |

通用辅助 `src/security/crypto_util.*`：`RandomBytes`、`RandomHex`、`Sha256Hex`、`ConstantTimeEquals`、`IsLowerHex`（OpenSSL）。

## 4. 会话 token

源码 `src/security/token.*`。

- 生成：32 字节随机数 → 64 位小写 hex；格式校验 `IsWellFormedSessionToken`。
- Redis 只存 `SHA-256(token)`，不存明文：

  | Redis 键 | 值 | TTL |
  |---|---|---|
  | `session:<sha256(token)>` | `username` | `<session><ttl_sec>`（默认 86400 秒，范围 60..2592000） |
  | `session_user:<username>` | 当前有效 token 的 SHA-256 | 同 TTL |

- **顶号**：同一用户再次登录会覆盖 `session_user:<username>`，旧 token 校验失败（旧 `session:<hash>` 键自然过期）。
- 注销：删除上述两个键，幂等；重复注销返回成功。

## 5. 登录/注册限流（`src/security/rate_limiter.*`）

`FixedWindowLimiter`（非线程安全、有界 `max_keys`、可注入 `now_ms`，用于单线程 HTTP 处理上下文）。

| 接口 | 维度 | 限制 |
|---|---|---|
| `POST /api/login` | 来源 IP | 30 次 / 分钟 |
| `POST /api/login` | 用户名 | 10 次 / 分钟 |
| `POST /api/register` | 来源 IP | 10 次 / 分钟 |

超限返回 `429` + `{"code":1,"msg":"too many requests"}`，计入 `gb_auth_rate_limited_total`。

## 6. db_server 认证接口

路由在 `server/db_server/DbServer.cpp`，请求解析用 `ParseJsonBody<T>`：**仅接受 JSON、请求体 ≤ 8 KiB**，不再支持 query string 传递用户名/密码。

| 接口 | 请求体 | 成功响应 | 失败 |
|---|---|---|---|
| `POST /api/register` | `{"username","password"}` | `{"code":0,"msg":"ok"}` | 用户名需 3..32 位 `[A-Za-z0-9_]`、密码 8..128 字节无控制字符，非法 400；已存在 409 |
| `POST /api/login` | `{"username","password"}` | `{"gateway","token","expires_in"}`（gateway 取自用户表） | 统一 401 `invalid credentials` |
| `POST /api/session/verify` | `{"token"}` | `{"username","gateway"}` | 401 `invalid session` |
| `POST /api/logout` | `{"token"}` | `{"code":0,"msg":"ok"}`（幂等） | — |

- 登录成功日志只记录来源 IP，**不再打印含密码的请求体**（脱敏）。
- 认证指标：`gb_auth_login_success_total`、`gb_auth_login_failed_total`、`gb_auth_register_total`、`gb_auth_session_issued_total`、`gb_auth_rate_limited_total`（见 [可观测模块指标清单](../observability/README.md)）。
- 说明：`gateway_server` 目前仍是空壳，尚未在客户端握手中调用 `/api/session/verify`。

### 调用示例

```bash
curl -s -X POST http://127.0.0.1:20000/api/register \
  -H 'Content-Type: application/json' -d '{"username":"alice","password":"correct-horse-8"}'

curl -s -X POST http://127.0.0.1:20000/api/login \
  -H 'Content-Type: application/json' -d '{"username":"alice","password":"correct-horse-8"}'
# => {"code":0,"msg":"ok","data":{"gateway":"...","token":"<64 hex>","expires_in":86400}}

curl -s -X POST http://127.0.0.1:20000/api/session/verify \
  -H 'Content-Type: application/json' -d '{"token":"<64 hex>"}'

curl -s -X POST http://127.0.0.1:20000/api/logout \
  -H 'Content-Type: application/json' -d '{"token":"<64 hex>"}'
```

## 7. admin 管理面鉴权

- token 来自 `<admin><token>`（`env:GB_ADMIN_TOKEN` 至少 16 字符），仅内存持有，不写日志。
- 除 `/healthz`、`/livez`、`/readyz` 外均需 `Authorization: Bearer <token>`；使用常量时间比较，失败返回 401 并带 `WWW-Authenticate`。
- 审计日志：`[Admin] op=<op> remote=<ip> result=ok|fail|bad_request`（写日志等级修改、Lua reload/rollback 等）。

## 8. Redis/PG 连接口令校验

- `DbServer::LoadDbConfig` / `LoadRedisConfig` 改为带校验的 bool 版本：端口、主机、库名、超时、口令等逐项检查，错误信息明确；
- Lua 绑定 `redis.Connect` / `pg.AsyncConnect` 同样解析校验，非法配置拒绝发起连接并回调错误；
- 详细校验点与重连行为见 [中间件模块](../middleware/README.md)。

## 9. 安全相关测试

| 文件 | 覆盖 |
|---|---|
| `tests/unit/password_hasher_test.cpp` | Argon2id 往返、PHC 前缀、旧 MD5 兼容与 `OkNeedsRehash`、篡改哈希拒绝、`DummyHash` |
| `tests/unit/session_token_test.cpp` | token 生成格式、SHA-256 哈希、格式校验 |
| `tests/unit/rate_limiter_test.cpp` | 固定窗口计数、窗口过期、Key 上限与淘汰 |
| `tests/unit/config_value_test.cpp` | `env:`/`file:`/字面量解析、空值拒绝、文件尾部换行处理 |
| `tests/unit/admin_config_test.cpp` | token 缺失/过短、admin 节点开关、配置校验 |
| `tests/unit/admin_server_test.cpp` | 探针、Bearer 401/200、`/version`、日志级别修改 |
| `tests/lua/unit/config_validation_test.lua` | Lua 侧 Redis/PG 配置类型与范围校验 |

实机冒烟记录（本机）：注册/重复 409/非法 400/错误与未知 401/query 登录 400/登录返回 gateway+token/verify/顶号旧 token 失效/logout/第 11 次登录 429；PG 中密码为 `$argon2id$...`；手工插入的旧 MD5 用户登录后自动升级。
