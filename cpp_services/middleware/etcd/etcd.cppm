// ============================================================================
// gb.middleware.etcd — EtcdManager、自有线程池协程等待器、服务注册与 服务目录快照
// 分片（同目录 <模块名>-<分片>.cppm）：manager（错误码/结果/EtcdManager）/ detail（EtcdPoolAwaiter 协程桥）/
//                registry（GbServiceInstance/RegistryCache/ServiceRegistry）/ directory（ServiceDirectory）
// 外部统一 import gb.middleware.etcd;；分片之间用 import :<name>;
// ============================================================================
module;
#include <chrono>
#include <system_error>
#include <asio/error.hpp>
export module gb.middleware.etcd;
export import gb.base.define;
export import gb.base.handoff;
export import gb.base.log;
export import gb.base.metrics;
export import gb.base.misc;
export import gb.net.base;

export import :manager;
export import :detail;
export import :registry;
export import :directory;
