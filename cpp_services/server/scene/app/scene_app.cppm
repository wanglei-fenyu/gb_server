// ============================================================================
// gb.server.scene.app — scene 服务的处理器、分片逻辑与 SceneApp
// 分片（同目录 <模块名>-<分片>.cppm）：handlers（SceneHandlers）/ app（SceneWorkerLogic 与 SceneApp）
// 外部统一 import gb.server.scene.app;；分片之间用 import :<name>;
// ============================================================================
module;
#include <chrono>
#include <system_error>
#include <asio/error.hpp>

class SceneClientMessage;
export module gb.server.scene.app;
export import gb.base.metrics;
export import gb.net.io;
export import gb.runtime.app;
export import gb.runtime.worker;
export import gb.server.scene.core;

export import :handlers;
export import :application;
