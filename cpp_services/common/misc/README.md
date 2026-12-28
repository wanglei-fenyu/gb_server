# 通用工具（misc）

一句话：**各模块都会用到的零碎工具集合**：单例、路径、配置密钥解析、MD5、字符串/端点工具、原子量与时间辅助。
业务专属策略不放这里：首次登录选址 `player_picker.*` 已归位到 `cpp_services/server/db_server/`。

## 目录里有什么

| 文件 | 作用 |
|---|---|
| `singleton.h` | `Singleton<T>` 基类，`T::Instance()` 懒加载（inline static，创建时不加锁） |
| `config_value.h/.cpp` | **密钥注入**：`gb::config::ResolveValue` / `ResolveSecret`，支持 `env:` / `file:` / 字面量 |
| `res_path.h/.cpp` | `ResPath`：资源根目录、可执行目录、`FindResPath` 路径规范化 |
| `md5.hpp` | `MD5::MD5Hash64`（RPC method → uint64 映射、旧密码哈希兼容） |
| `util_string.h` | `strutil::trim/format/parse_port/parse_int` 等字符串与数值工具 |
| `endpoint_help.h/.cpp` | 端点字符串格式化与解析 |
| `atomic.h` / `timer_help.h` | 原子量、时间辅助 |
| `process_io_context.h/.cpp` | 进程级 `io_context` |
| `config_loader.h/.cpp`、`runtime_config.h/.cpp`、`env_file.h/.cpp` | 配置加载、运行期配置与 `.env` 文件解析 |
| `nats_subject.h/.cpp` | NATS subject 命名规范（C++ / Go / 四个 server 共用的契约） |
| `snowflake.h/.cpp` | 雪花 ID 生成器：时间(41)\|类型(5)\|实例(7)\|序列(10)，db/game 等共用，进程内线程安全 |

## 最常用的：密钥注入

配置文件里**不写明文口令**，写引用：

```yaml
# resource/config/config.yml（结构）里用 ${KEY} 引用 .env 中的敏感值
pgsql:
  password: "${GB_PG_PASSWORD}"
admin:
  token: "${GB_ADMIN_TOKEN}"
```

`env:VAR` 与 `file:PATH` 写法仍由 `ResolveSecret` 支持（Docker secrets 通道）：

```cpp
std::string pwd = gb::config::ResolveSecret(raw);  // 解析结果为空视为失败
```

| 写法 | 行为 |
|---|---|
| `env:GB_PG_PASSWORD` | 按「进程 env 优先、`.env` 兜底」取值；未设置或空串失败 |
| `file:/run/secrets/pg_password` | 读文件内容并去掉尾部 `\r`/`\n` |
| 其它 | 按字面量使用（只用于非敏感配置） |

适用项：`config.yml` 的 `pgsql.password`、`redis.password`、`admin.token`（这些已用 `${KEY}` 展开，
`ResolveSecret` 主要用于 `file:PATH` / `env:VAR` 通道）。
校验规则：PG 必须配置口令；Redis 非回环地址必须配置口令；admin token 至少 16 字符。
启动阶段校验失败直接退出码 1。详见 [安全模块](../security/README.md)。

## 单例怎么用

```cpp
class NetworkManager : public gb::Singleton<NetworkManager> { ... };
NetworkManager::Instance()->Dispatch(...);
```

注意：单例创建**不是线程安全的**（依赖 C++17 inline static），框架保证在启动阶段单线程初始化完成后才被并发访问。

## 注意点

- `strutil::format` 结果短于 SSO capacity 时返回空串的问题已修复，有涉及格式化路径时可加用例兜底。
- `AppTypeMgr::TryGetServerIpPort` 对缺失节点、非法字段、语法错误、文件缺失都给出明确报错
  （`tests/unit/config/config_validate_test.cpp` 覆盖）。

## 相关测试

`tests/unit/config/config_value_test.cpp`、`tests/unit/misc/misc_test.cpp`（MD5 已知向量、端点格式化、`strutil`、`ResPath`）、
`tests/unit/observability/admin_config_test.cpp`。见 [测试手册](../../../tests/README.md)。
