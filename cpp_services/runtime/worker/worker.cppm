// ============================================================================
// gb.runtime.worker — Worker / 线程池 / Lua 热重载 聚合模块
//
// 实现按主题拆分为同目录模块分片（`export module gb.runtime.worker : <name>;`）：
//   core         Worker / WorkerManager / WorkerExecutor / GbAsyncExecutor
//   sharding     分片约定（ShardIndexOf / ShardWorkerIndex / ShardSet）
//   thread_pool  抢占式线程池 ThreadPool / ThreadPoolScheduler / 协程 Awaiter
//   lua_reload   Lua 热重载（gb::lua_reload）
// 外部统一 `import gb.runtime.worker;`，由本主接口单元 re-export 全部分片；
// 分片之间的依赖用 `import :<name>;`（只有模块内部可见，不暴露给外部模块）。
// ============================================================================
export module gb.runtime.worker;

export import gb.base.define;
export import gb.base.handoff;
export import gb.base.log;
export import gb.base.metrics;
export import gb.base.misc;
export import gb.base.timer;
export import gb.script.core;

export import :core;
export import :sharding;
export import :thread_pool;
export import :lua_reload;
