// ============================================================================
// gb.base.handoff — 协程挂起/恢复握手与回调 Awaiter
// 分片：core（Handoff 三态原子状态机）/ callback_awaiter（CoroRuntimeHooks + CallbackAwaiter<T>）
// ============================================================================
export module gb.base.handoff;
export import :core;
export import :callback_awaiter;
