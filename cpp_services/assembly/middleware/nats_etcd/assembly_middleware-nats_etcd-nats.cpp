module;
#include <source_location>
#include <utility>

#include <string>
#include <vector>
#include <chrono>
#include <memory>
#include <cstring>
#include <cstdint>
#include <cstddef>
#include <sol/sol.hpp>
#include <lua.hpp>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <google/protobuf/message.h>
#include <asio.hpp>
#include <asio/error.hpp>
#include <optional>
#include <bsoncxx/array/view.hpp>
#include <bsoncxx/document/view.hpp>
#include <bsoncxx/types/bson_value/view.hpp>
#include <mutex>
#include <thread>
#include <bsoncxx/array/value.hpp>
#include <bsoncxx/document/value.hpp>
module gb.assembly.middleware;
import gb.base.define;
import gb.base.log;
import gb.middleware.nats;
import gb.middleware.redis;
import gb.net.io;
import gb.runtime.worker;
import gb.script.core;
using namespace gb;

namespace
{
// nats.AsyncRequest 内部实现：显式参数，供各绑定与 Await 桥复用。
void NatsAsyncRequestImpl(const std::string&          subject,
                          const std::vector<uint8_t>& meta_bytes,
                          const std::string&          data_str,
                          sol::main_function          callback,
                          int                         timeout_ms)
{
    if (!callback.valid())
        return;

    Meta meta{};
    if (meta_bytes.size() >= kMetaWireSize)
        std::memcpy(&meta, meta_bytes.data(), kMetaWireSize);

    std::vector<uint8_t> data(data_str.begin(), data_str.end());
    auto cb_ptr = std::make_shared<sol::main_function>(std::move(callback));

    NatsManager::Instance()->AsyncRequest(
        subject,
        meta,
        data,
        [cb_ptr](int ec, std::vector<uint8_t> body) {
            if (!cb_ptr || !cb_ptr->valid())
                return;

            if (ec != NatsError::OK)
            {
                (*cb_ptr)("nats request failed", sol::lua_nil);
                return;
            }

            std::string body_str(reinterpret_cast<const char*>(body.data()), body.size());
            (*cb_ptr)("", body_str);
        },
        std::chrono::milliseconds(timeout_ms));
}

// 组装 Lua 侧统一的 meta 表
sol::table MakeMetaTable(sol::state_view lua, const Meta& meta)
{
    sol::table meta_tbl = lua.create_table();
    meta_tbl["mode"]          = static_cast<int>(meta.mode);
    meta_tbl["user_unique_id"] = meta.user_unique_id;
    meta_tbl["type"]          = meta.type;
    meta_tbl["method"]        = meta.method;
    meta_tbl["sequence"]      = meta.sequence;
    meta_tbl["compress_type"] = static_cast<int>(meta.compress_type);
    return meta_tbl;
}

// 原始字节模式：handler(meta_tbl, body_str, reply_to)
NatsHandler MakeRawLuaHandler(sol::main_function handler_fn)
{
    if (!handler_fn.valid())
        return {};
    return [handler_fn](const Meta& meta, const std::vector<uint8_t>& body,
                        const std::string& reply_to) {
        sol::state_view lua(handler_fn.lua_state());
        sol::table meta_tbl = MakeMetaTable(lua, meta);
        std::string body_str(reinterpret_cast<const char*>(body.data()), body.size());
        handler_fn(meta_tbl, body_str, reply_to);
    };
}

// protobuf / msgpack 模式：handler(meta_tbl, proto_tbl / values_tbl, reply_to)
NatsHandler MakeModeLuaHandler(sol::main_function handler_fn, const std::string& mode)
{
    if (!handler_fn.valid())
        return {};

    if (mode == "msgpack")
    {
        return [handler_fn](const Meta& meta, const std::vector<uint8_t>& body,
                            const std::string& reply_to) {
            lua_State* L = handler_fn.lua_state();
            sol::state_view lua(L);
            sol::table meta_tbl = MakeMetaTable(lua, meta);

            // 解包 msgpack 数据到 values 表。
            // 注意：unpack 会把解出的值压到 Lua 栈上，必须记录旧栈顶并在
            // 填充完成后恢复，否则每条消息都会泄漏栈空间。
            const int stack_top_before = lua_gettop(L);
            sol::variadic_args unpacked = gb::msgpack::unpack(lua, body);
            const int count = static_cast<int>(unpacked.size());
            sol::table values_tbl = lua.create_table();
            for (int i = 0; i < count; ++i)
            {
                sol::object v = unpacked.get<sol::object>(i);
                values_tbl[i + 1] = std::move(v);
            }
            lua_settop(L, stack_top_before);

            handler_fn(meta_tbl, values_tbl, reply_to);
        };
    }

    // 把 mode 当作 protobuf 类型名
    return [handler_fn, mode](const Meta& meta, const std::vector<uint8_t>& body,
                              const std::string& reply_to) {
        sol::state_view lua(handler_fn.lua_state());
        sol::table meta_tbl = MakeMetaTable(lua, meta);

        auto create_msg_fn = lua["create_msg"];
        if (!create_msg_fn.valid())
        {
            handler_fn(meta_tbl, sol::nil, reply_to);
            return;
        }
        sol::object lua_msg = create_msg_fn(mode);
        google::protobuf::Message* msg = lua_msg.as<google::protobuf::Message*>();
        if (!msg || !msg->ParseFromArray(body.data(), static_cast<int>(body.size())))
        {
            handler_fn(meta_tbl, sol::nil, reply_to);
            return;
        }
        handler_fn(meta_tbl, lua_msg, reply_to);
    };
}
} // namespace

void register_nats(std::shared_ptr<Script>& scriptPtr)
{
    auto nats = scriptPtr->create_table("nats");

    // ── 连接 / 断开连接 ──────────────────────────
    nats["Connect"] = [](const std::string& url) -> int {
        return NatsManager::Instance()->Connect(url);
    };
    nats["Disconnect"] = []() {
        NatsManager::Instance()->Disconnect();
    };
    nats["IsConnected"] = []() -> bool {
        return NatsManager::Instance()->IsConnected();
    };

    // ── 发布（重载：原始字节 / protobuf / msgpack）──
    // Publish(subject, meta_bytes, data_str)
    // Publish(subject, meta_bytes, proto_msg)
    // Publish(subject, meta_bytes, ...)
    // meta_bytes = BuildMeta 的输出
    nats["Publish"] = sol::overload(
        // 原始字节变体
        [](const std::string&          subject,
           const std::vector<uint8_t>& meta_bytes,
           const std::string&          data_str) {
            Meta meta{};
            if (meta_bytes.size() >= kMetaWireSize)
                std::memcpy(&meta, meta_bytes.data(), kMetaWireSize);
            std::vector<uint8_t> data(data_str.begin(), data_str.end());
            NatsManager::Instance()->Publish(subject, meta, data);
        },
        // protobuf 变体
        [](const std::string&          subject,
           const std::vector<uint8_t>& meta_bytes,
           sol::object                  proto_obj) {
            google::protobuf::Message* msg = proto_obj.as<google::protobuf::Message*>();
            if (!msg)
            {
                gb::log::Error(std::source_location::current(), "[Lua] Publish: argument is not a protobuf message");
                return;
            }
            Meta meta{};
            if (meta_bytes.size() >= kMetaWireSize)
                std::memcpy(&meta, meta_bytes.data(), kMetaWireSize);
            NatsManager::Instance()->Publish(subject, meta, *msg);
        },
        // msgpack 变参变体
        [](const std::string&          subject,
           const std::vector<uint8_t>& meta_bytes,
           sol::variadic_args           args) {
            Meta meta{};
            if (meta_bytes.size() >= kMetaWireSize)
                std::memcpy(&meta, meta_bytes.data(), kMetaWireSize);
            auto data = gb::msgpack::pack(args);
            NatsManager::Instance()->Publish(subject, meta, data);
        }
    );

    // ── 回复（重载：原始字节 / protobuf / msgpack）──
    // Reply(reply_to, meta_bytes, data_str)
    // Reply(reply_to, meta_bytes, proto_msg)
    // Reply(reply_to, meta_bytes, ...)
    // 在 Subscribe 处理器内调用，用于回复 Request。
    nats["Reply"] = sol::overload(
        // 原始字节变体
        [](const std::string&          reply_to,
           const std::vector<uint8_t>& meta_bytes,
           const std::string&          data_str) {
            Meta meta{};
            if (meta_bytes.size() >= kMetaWireSize)
                std::memcpy(&meta, meta_bytes.data(), kMetaWireSize);
            std::vector<uint8_t> data(data_str.begin(), data_str.end());
            NatsManager::Instance()->Reply(reply_to, meta, data);
        },
        // protobuf 变体
        [](const std::string&          reply_to,
           const std::vector<uint8_t>& meta_bytes,
           sol::object                  proto_obj) {
            google::protobuf::Message* msg = proto_obj.as<google::protobuf::Message*>();
            if (!msg)
            {
                gb::log::Error(std::source_location::current(), "[Lua] Reply: argument is not a protobuf message");
                return;
            }
            Meta meta{};
            if (meta_bytes.size() >= kMetaWireSize)
                std::memcpy(&meta, meta_bytes.data(), kMetaWireSize);
            NatsManager::Instance()->Reply(reply_to, meta, *msg);
        },
        // msgpack 变参变体
        [](const std::string&          reply_to,
           const std::vector<uint8_t>& meta_bytes,
           sol::variadic_args           args) {
            Meta meta{};
            if (meta_bytes.size() >= kMetaWireSize)
                std::memcpy(&meta, meta_bytes.data(), kMetaWireSize);
            auto data = gb::msgpack::pack(args);
            NatsManager::Instance()->Reply(reply_to, meta, data);
        }
    );

    // ── 订阅（重载：原始字节 / protobuf / msgpack）──
    // Subscribe(subject, handler)                    → 广播（每订阅者各收一份）
    // Subscribe(subject, handler, proto_name)        → 解码 protobuf
    // Subscribe(subject, handler, "msgpack")         → 解码 msgpack
    nats["Subscribe"] = sol::overload(
        // 原始字节：handler(meta_tbl, body_str, reply_to)
        [](const std::string& subject, sol::main_function handler_fn) {
            if (!handler_fn.valid())
                return;
            NatsManager::Instance()->Subscribe(subject, MakeRawLuaHandler(std::move(handler_fn)));
        },
        // protobuf / msgpack：handler(meta_tbl, proto_tbl, reply_to)
        //             或 handler(meta_tbl, values_tbl, reply_to)
        [](const std::string& subject, sol::main_function handler_fn, const std::string& mode) {
            if (!handler_fn.valid())
                return;
            NatsManager::Instance()->Subscribe(
                subject, MakeModeLuaHandler(std::move(handler_fn), mode));
        });

    // ── 队列订阅（同队列组内负载均衡，每条消息只投给其中一个成员）──
    // QueueSubscribe(subject, queue, handler)
    // QueueSubscribe(subject, queue, handler, proto_name)
    // QueueSubscribe(subject, queue, handler, "msgpack")
    nats["QueueSubscribe"] = sol::overload(
        [](const std::string& subject, const std::string& queue,
           sol::main_function handler_fn) {
            if (!handler_fn.valid())
                return;
            NatsManager::Instance()->QueueSubscribe(
                subject, queue, MakeRawLuaHandler(std::move(handler_fn)));
        },
        [](const std::string& subject, const std::string& queue,
           sol::main_function handler_fn, const std::string& mode) {
            if (!handler_fn.valid())
                return;
            NatsManager::Instance()->QueueSubscribe(
                subject, queue, MakeModeLuaHandler(std::move(handler_fn), mode));
        });

    // ── 分片订阅（多逻辑 Worker 服务）──
    // SubscribeSharded(subject, queue, handler[, mode])
    // 每个 Worker 的 Lua 状态各自登记自己这一片的处理器；进程内只建立一条 NATS 订阅，
    // 消息按 meta.user_unique_id 选分片投递到对应 Worker 的 Lua 状态执行（为 0 时轮询）。
    // queue 传 "" 表示不进队列组（同一进程内仍是唯一订阅）。
    nats["SubscribeSharded"] = sol::overload(
        [](const std::string& subject, const std::string& queue,
           sol::main_function handler_fn) {
            if (!handler_fn.valid())
                return;
            size_t wi = 0;
            if (auto cur = WorkerManager::Instance()->GetCurWorker())
                wi = cur->GetIndex();
            NatsManager::Instance()->RegisterShardSlot(
                subject, queue, wi, {}, MakeRawLuaHandler(std::move(handler_fn)));
        },
        [](const std::string& subject, const std::string& queue,
           sol::main_function handler_fn, const std::string& mode) {
            if (!handler_fn.valid())
                return;
            size_t wi = 0;
            if (auto cur = WorkerManager::Instance()->GetCurWorker())
                wi = cur->GetIndex();
            NatsManager::Instance()->RegisterShardSlot(
                subject, queue, wi, {}, MakeModeLuaHandler(std::move(handler_fn), mode));
        });

    // ── 按消息编号登记分片订阅（一个主题多个消息编号）──
    // SubscribeShardedType(subject, queue, msg_type, handler[, mode])
    // 与 SubscribeSharded 共用同一条 NATS 订阅；消息由 Router 选线程后，
    // 在目标 Worker 里按 meta.type 找到这里登记的回调。
    nats["SubscribeShardedType"] = sol::overload(
        [](const std::string& subject, const std::string& queue,
           uint32_t msg_type, sol::main_function handler_fn) {
            if (!handler_fn.valid())
                return;
            size_t wi = 0;
            if (auto cur = WorkerManager::Instance()->GetCurWorker())
                wi = cur->GetIndex();
            NatsManager::Instance()->RegisterShardTypeHandler(
                subject, queue, wi, msg_type, MakeRawLuaHandler(std::move(handler_fn)));
        },
        [](const std::string& subject, const std::string& queue,
           uint32_t msg_type, sol::main_function handler_fn, const std::string& mode) {
            if (!handler_fn.valid())
                return;
            size_t wi = 0;
            if (auto cur = WorkerManager::Instance()->GetCurWorker())
                wi = cur->GetIndex();
            NatsManager::Instance()->RegisterShardTypeHandler(
                subject, queue, wi, msg_type, MakeModeLuaHandler(std::move(handler_fn), mode));
        });

    // ── AsyncRequest（异步请求）───────────────────────────────────────────────
    // 公开绑定：AsyncRequest(subject, meta_bytes, data_str, callback(err, body_str)[, timeout_ms])
    //        或 AsyncRequest(subject, meta_bytes, data_str, timeout_ms[, callback(err, body_str)])
    // 两种顺序都接受，与 AsyncRequestMsgpack/AsyncRequestProto（回调在最后）以及 nats.Await 桥保持一致。
    nats["AsyncRequest"] = [](const std::string&          subject,
                              const std::vector<uint8_t>& meta_bytes,
                              const std::string&          data_str,
                              sol::variadic_args          args) {
        std::vector<sol::object> argv;
        argv.reserve(static_cast<size_t>(args.size()));
        for (auto it = args.begin(); it != args.end(); ++it)
            argv.emplace_back(*it);

        sol::main_function callback;
        int                timeout_ms = 5000;

        if (!argv.empty() && argv.back().is<sol::function>())
        {
            // 新顺序：(..., callback[, timeout_ms])
            callback = argv.back().as<sol::main_function>();
            argv.pop_back();
            if (!argv.empty() && argv.back().is<int>())
            {
                timeout_ms = argv.back().as<int>();
                argv.pop_back();
            }
        }
        else
        {
            // 旧顺序：(..., timeout_ms, callback)
            if (!argv.empty() && argv.back().is<int>())
            {
                timeout_ms = argv.back().as<int>();
                argv.pop_back();
            }
            if (!argv.empty() && argv.back().is<sol::function>())
            {
                callback = argv.back().as<sol::main_function>();
                argv.pop_back();
            }
        }

        if (!callback.valid())
        {
            gb::log::Error(std::source_location::current(), "[Lua] AsyncRequest: missing callback");
            return;
        }

        NatsAsyncRequestImpl(subject, meta_bytes, data_str, std::move(callback), timeout_ms);
    };

    // AsyncRequestMsgpack(subject, meta_bytes, ...[, timeout_ms], callback)
    // callback(err, 解包值...)
    nats["AsyncRequestMsgpack"] = [scriptPtr](const std::string& subject,
                                                   const std::vector<uint8_t>& meta_bytes,
                                                   sol::variadic_args args) {
        std::vector<sol::object> argv;
        argv.reserve(static_cast<size_t>(args.size()));
        for (auto it = args.begin(); it != args.end(); ++it)
            argv.emplace_back(*it);

        if (argv.empty() || !argv.back().is<sol::function>())
        {
            gb::log::Error(std::source_location::current(), "[Lua] AsyncRequestMsgpack: missing callback");
            return;
        }

        sol::main_function callback = argv.back().as<sol::main_function>();
        argv.pop_back();

        int timeout_ms = 5000;
        if (!argv.empty() && argv.back().is<int>())
        {
            timeout_ms = argv.back().as<int>();
            argv.pop_back();
        }

        sol::state_view lua(scriptPtr->lua_state());
        sol::table req_vals = lua.create_table();
        for (size_t i = 0; i < argv.size(); ++i)
            req_vals[i + 1] = argv[i];

        std::vector<uint8_t> req_data = gb::msgpack::pack(req_vals);
        std::string req_payload(reinterpret_cast<const char*>(req_data.data()), req_data.size());

        NatsAsyncRequestImpl(subject, meta_bytes, req_payload, std::move(callback), timeout_ms);
    };

    // AsyncRequestProto(subject, meta_bytes, request_proto_obj, response_proto_name[, timeout_ms], callback)
    // callback(err, 响应 protobuf 对象)
    nats["AsyncRequestProto"] = [scriptPtr](const std::string&          subject,
                                             const std::vector<uint8_t>& meta_bytes,
                                             sol::object                  request_obj,
                                             const std::string&           response_proto,
                                             sol::variadic_args           args) {
        std::vector<sol::object> argv;
        argv.reserve(static_cast<size_t>(args.size()));
        for (auto it = args.begin(); it != args.end(); ++it)
            argv.emplace_back(*it);

        if (argv.empty() || !argv.back().is<sol::function>())
        {
            gb::log::Error(std::source_location::current(), "[Lua] AsyncRequestProto: missing callback");
            return;
        }

        sol::main_function callback = argv.back().as<sol::main_function>();
        argv.pop_back();

        int timeout_ms = 5000;
        if (!argv.empty() && argv.back().is<int>())
        {
            timeout_ms = argv.back().as<int>();
            argv.pop_back();
        }

        google::protobuf::Message* req_msg = request_obj.as<google::protobuf::Message*>();
        if (!req_msg)
        {
            callback("invalid protobuf request", sol::lua_nil);
            return;
        }

        std::string req_payload;
        if (!req_msg->SerializeToString(&req_payload))
        {
            callback("protobuf serialize failed", sol::lua_nil);
            return;
        }

        auto cb_ptr = std::make_shared<sol::main_function>(std::move(callback));

        Meta meta{};
        if (meta_bytes.size() >= kMetaWireSize)
            std::memcpy(&meta, meta_bytes.data(), kMetaWireSize);

        std::vector<uint8_t> req_data(req_payload.begin(), req_payload.end());
        sol::state_view lua(scriptPtr->lua_state());
        NatsManager::Instance()->AsyncRequest(
            subject,
            meta,
            req_data,
            [scriptPtr, cb_ptr, response_proto](int ec, std::vector<uint8_t> body) {
                if (!cb_ptr || !cb_ptr->valid())
                    return;

                if (ec != NatsError::OK)
                {
                    (*cb_ptr)("nats request failed", sol::lua_nil);
                    return;
                }

                std::string body_str(reinterpret_cast<const char*>(body.data()), body.size());
                sol::state_view lua(scriptPtr->lua_state());
                sol::object create_msg_fn_obj = lua["create_msg"];
                if (!create_msg_fn_obj.valid() || !create_msg_fn_obj.is<sol::function>())
                {
                    (*cb_ptr)("create_msg not found", sol::lua_nil);
                    return;
                }

                sol::function create_msg_fn = create_msg_fn_obj.as<sol::function>();
                sol::object rsp_obj = create_msg_fn(response_proto);
                google::protobuf::Message* rsp_msg = rsp_obj.as<google::protobuf::Message*>();
                if (!rsp_msg || !rsp_msg->ParseFromArray(body.data(), static_cast<int>(body.size())))
                {
                    (*cb_ptr)("protobuf parse failed", sol::lua_nil);
                    return;
                }

                (*cb_ptr)("", rsp_obj);
            },
            std::chrono::milliseconds(timeout_ms));
    };

    // ═══════════════════════════════════════════════════════════════════════
    // Lua 协程桥接 — nats.Await(method, ...)
    //
    // 目前支持：
    //   nats.Await("Request", subject, meta_bytes, body_str [, timeout_ms])
    //   nats.Await("RequestMsgpack", subject, meta_bytes, ... [, timeout_ms])
    //   nats.Await("RequestProto", subject, meta_bytes, request_proto, response_proto_name [, timeout_ms])
    // ═══════════════════════════════════════════════════════════════════════

    lua_State* L = nats.lua_state();
    luaL_dostring(L, R"(
        if not nats.Await then
            function nats.Await(method, ...)
                local co, ismain = coroutine.running()
                if not co or ismain then
                    error("nats.Await() must be called from a coroutine")
                end

                local args = { ... }
                local results = nil
                local yielded = false

                local function cb(...)
                    results = { ... }
                    if yielded then
                        local ok, err = coroutine.resume(co)
                        if not ok then
                            error("nats.Await() resume failed: " .. tostring(err))
                        end
                    end
                end

                args[#args + 1] = cb
                if method ~= "Request" and method ~= "RequestMsgpack" and method ~= "RequestProto" then
                    error("Unknown await method: nats." .. tostring(method))
                end
                local async_fn = nats["Async" .. method]
                if not async_fn then
                    error("Unknown async method: nats.Async" .. method)
                end

                async_fn(table.unpack(args))

                if results == nil then
                    yielded = true
                    coroutine.yield()
                    yielded = false
                end

                return table.unpack(results)
            end
        end
    )");

    gb::log::Info(std::source_location::current(), "NATS Lua API registered (async + await)");
}
