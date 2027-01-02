// ============================================================================
// gb.server.scene.core — scene 服务的纯逻辑：场景分片、认证缓存、进入仲裁与片→Worker 映射
// 分片（同目录 <模块名>-<分片>.cppm）：scene（SceneShard / SceneAuthCache / SceneEnterTable）/
// slice_worker（SliceWorkerTable 片到 Worker 映射）
// 外部统一 import gb.server.scene.core;；分片之间用 import :<name>;
// ============================================================================
module;
#include <chrono>
#include <system_error>
#include <asio/error.hpp>
export module gb.server.scene.core;
export import gb.net.io;
export import gb.runtime.worker;

export import :scene;
export import :slice_worker;
