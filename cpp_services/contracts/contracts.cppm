// ============================================================================
// gb.contracts — 跨服务契约（应用类型/消息清单/NATS subject 规范/运行期配置结构）
// 分片与实现单元一一对应：app_types / message_catalog / nats_subject / runtime_config
// ============================================================================
export module gb.contracts;
export import gb.base.config;
export import gb.base.misc;

export import :app_types;
export import :db_owner;
export import :message_catalog;
export import :nats_subject;
export import :runtime_config;
