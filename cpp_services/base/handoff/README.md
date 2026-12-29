# 协程挂起握手（handoff）

一句话：`gb.base.handoff`：`Handoff` 三态原子挂起/完成裁决，以及把回调式异步接口包成可 `co_await` 的 `CallbackAwaiter` / 协程恢复钩子。

## 目录里有什么

模块 `gb.base.handoff` 独占本目录，文件扁平放置：主接口 `<模块名>.cppm`、分片 `<模块名>-<分片>.cppm`、实现单元 `<模块名>[-<分片>].cpp`。
分片只在本模块内使用，外部统一 `import gb.base.handoff;`。

| 文件 | 分片 | 作用 |
|---|---|---|
| `handoff-callback_awaiter.cppm` | `:callback_awaiter` | 回调式异步接口 → 可 co_await 的 Awaiter |
| `handoff-core.cppm` | `:core` | Handoff 单原子三态挂起/完成裁决 |
| `handoff.cppm`（主接口） | — | 协程挂起/恢复握手与回调 Awaiter |
| `handoff.cpp` | — | 实现单元（`module gb.base.handoff;`） |
