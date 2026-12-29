# 配置解析（config）

一句话：`gb.base.config`：`env:` / `file:` 配置值解析、集群命名规则，以及 `ConfigLoader`（config.yml / .env 加载与端点推导）。

## 目录里有什么

模块 `gb.base.config` 独占本目录，文件扁平放置：主接口 `<模块名>.cppm`、分片 `<模块名>-<分片>.cppm`、实现单元 `<模块名>[-<分片>].cpp`。
分片只在本模块内使用，外部统一 `import gb.base.config;`。

| 文件 | 分片 | 作用 |
|---|---|---|
| `config-config_loader.cppm` | `:config_loader` | Endpoint 与 ConfigLoader |
| `config-config_value.cppm` | `:config_value` | 配置值解析与集群命名规则 |
| `config.cppm`（主接口） | — | 配置值解析（env:/file:）、集群命名规则与 ConfigLoader |
| `config-config_loader.cpp` | — | 实现单元（`module gb.base.config;`） |
| `config-config_value.cpp` | — | 实现单元（`module gb.base.config;`） |
