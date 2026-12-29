// ============================================================================
// gb.base.ctrl — 关闭阶段编排（ShutdownManager）与信号处理（SignalHandler）
// 实现按主题拆为同目录模块分片：shutdown / signal
// 外部统一 import gb.base.ctrl;；分片之间用 import :<name>;
// ============================================================================
export module gb.base.ctrl;
export import :shutdown;
export import :signal;
