// ============================================================================
// gb.base.metrics — 进程内指标注册表、领域指标分组与运维门面
// 分片：core（Registry/Label）/ group（MetricGroup）/ service（业务与基础设施指标）/
//       middleware（Redis/PG/Mongo/NATS/etcd）/ runtime（ThreadPool/Worker）/ facade（Metrics 门面与 HELP 登记）
// ============================================================================
export module gb.base.metrics;
export import :core;
export import :group;
export import :service;
export import :middleware;
export import :runtime;
export import :facade;
