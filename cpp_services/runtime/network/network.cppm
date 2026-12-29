// ============================================================================
// gb.runtime.network — 网络/RPC 处理器适配、RPC 调用与线程上下文、NetworkManager
// 分片（同目录 <模块名>-<分片>.cppm）：util（GetMsgData 与元组/函数特征辅助）/
//                rpc（RpcReply、Lua 桥、Net/Rpc 处理器工厂、RpcTimerPool、RpcCall 与线程上下文）/
//                network_manager（NetworkManager 与 RpcAwaitState/RpcCallAwaiter/CoRpc 协程桥）
// 外部统一 import gb.runtime.network;；分片之间用 import :<name>;
// 注：本模块头文件极重（asio/sol/lua），分片刻意保持浅依赖，避免 MSVC 分片 BMI 合并的编译时间膨胀。
// ============================================================================
module;
#include <chrono>
#include <system_error>
#include <asio/error.hpp>
export module gb.runtime.network;
export import gb.base.buffer;
export import gb.base.define;
export import gb.base.handoff;
export import gb.base.log;
export import gb.base.misc;
export import gb.base.msgpack;
export import gb.net.base;
export import gb.net.io;
export import gb.runtime.router;
export import gb.runtime.worker;
export import gb.script.core;
export import gb.base.proto_fwd;

export import :util;
export import :rpc;
export import :network_manager;
