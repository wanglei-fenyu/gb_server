# 通用工具（misc）

一句话：**各模块都会用到的零碎工具集合**：单例、路径、配置密钥解析、MD5、字符串/端点工具、原子量与时间辅助。
业务专属策略不放这里：首次登录选址 `player_picker` 已归位到 `cpp_services/server/db/core/player_picker/db_core-player_picker.cppm`；
配置解析（`gb.base.config`）也独立成模块，见 `cpp_services/base/config/`。

## 目录里有什么

模块 `gb.base.misc` 独占本目录，文件扁平放置：主接口 `misc.cppm`、分片 `<模块名>-<分片>.cppm`、实现单元 `<模块名>[-<分片>].cpp`。
分片只在本模块内使用（`export module <主模块> : <分片>;`，模块内 `import :<分片>;`），外部统一 `import <主模块>;`，不直接引用分片。

| 文件 | 分片 | 作用 |
|---|---|---|
| `misc.cppm`（主接口） | — | 基础工具聚合模块 |
| `misc-atomic.cppm` | `:atomic` | 原子操作函数模板封装 |
| `misc-env_file.cppm` | `:env_file` | dotenv 文件解析声明 |
| `misc-md5.cppm` | `:md5` | MD5 哈希（原名 misc/md5.hpp） |
| `misc-res_path.cppm` | `:res_path` | 资源根目录解析（ResPath 单例） |
| `misc-singleton.cppm` | `:singleton` | 线程安全 Meyer's Singleton |
| `misc-snowflake.cppm` | `:snowflake` | 雪花 ID 生成器（C++ / Go 共用的位域契约） |
| `misc-strutil.cppm` | `:strutil` | 字符串/数值解析与格式化工具 |
| `misc-time_util.cppm` | `:time_util` | steady_clock 时长换算 |
| `misc-env_file.cpp` | — | 实现单元（`module gb.base.misc;`） |
| `misc-res_path.cpp` | — | 实现单元（`module gb.base.misc;`） |
| `misc-snowflake.cpp` | — | 实现单元（`module gb.base.misc;`） |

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
class NetworkManager : public Singleton<NetworkManager> { ... };
NetworkManager::Instance()->Dispatch(...);
```

注意：`Singleton<T>` 是 Meyer's 单例（函数局部静态 + 实例自动析构），初始化线程安全；
但单例的业务初始化仍应放在启动阶段单线程完成，避免并发首次访问时的初始化顺序问题。

## 注意点

- `strutil::format` 结果短于 SSO capacity 时返回空串的问题已修复，有涉及格式化路径时可加用例兜底。
- `AppTypeMgr::TryGetServerIpPort` 对缺失节点、非法字段、语法错误、文件缺失都给出明确报错
  （`tests/unit/config/config_validate_test.cpp` 覆盖）。

## 相关测试

`tests/unit/config/config_value_test.cpp`、`tests/unit/misc/misc_test.cpp`（MD5 已知向量、端点格式化、`strutil`、`ResPath`）、
`tests/unit/observability/admin_config_test.cpp`。见 [测试手册](../../../tests/README.md)。
