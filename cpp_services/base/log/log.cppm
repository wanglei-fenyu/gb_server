// ============================================================================
// gb.base.log — 日志核心接口（gb::log）、GbLog 初始化与日志配置解析（gb::logcfg）
// 分片：core（日志函数模板/Check）/ gb_log（GbLog 与选项）/ config（配置解析与路径规则）
// ============================================================================
export module gb.base.log;
export import gb.base.trace;

export import :core;
export import :gb_log;
export import :config;
