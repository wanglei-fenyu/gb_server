// ============================================================================
// gb.runtime.app — App 主循环基类、ServerAssembly 装配接口与 ServerApp 服务基类
// 分片（同目录 <模块名>-<分片>.cppm）：application（App 主循环）/ assembly（ServerAssembly 装配接口）/ server_app（DefaultWorkerLogic 与 ServerApp）
// 外部统一 import gb.runtime.app;；分片之间用 import :<name>;
// ============================================================================
module;
#include <chrono>
#include <system_error>
#include <asio/error.hpp>
export module gb.runtime.app;
export import gb.base.ctrl;
export import gb.base.log;
export import gb.contracts;
export import gb.net.io;
export import gb.runtime.admin;
export import gb.runtime.network;
export import gb.runtime.worker;

export import :application;
export import :assembly;
export import :server_app;
