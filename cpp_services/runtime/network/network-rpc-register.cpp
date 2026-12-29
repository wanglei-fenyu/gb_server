module;

#include <string>
#include <vector>
#include <memory>
#include <cstdint>
#include <sol/sol.hpp>
#include <lua.hpp>
#include <asio.hpp>
#include <asio/error.hpp>
#include <asio/steady_timer.hpp>
#include <async_simple/coro/Lazy.h>
#include <tuple>
#include <type_traits>
#include <utility>
#include <functional>
#include <atomic>
#include <chrono>
#include <unordered_map>
#include <array>
#include <mutex>
#include <unordered_set>
#include <coroutine>
#include <optional>
module gb.runtime.network;
import gb.base.buffer;
import gb.base.define;
import gb.base.log;
import gb.base.misc;
import gb.base.msgpack;
import gb.net.base;
import gb.net.io;
import gb.runtime.router;
import gb.runtime.worker;
import gb.script.core;
namespace gb {void RegisterRpcLua(std::shared_ptr<Script>& scriptPtr)
{
    // 获取 register_net() 创建的既有 "net" 表
    sol::table network = (*scriptPtr)["net"];

    // ── 服务端 RPC 处理器注册 ──
    network["Register"] = [](std::string method, sol::function f) {
        gb::NetworkManager::Instance()->Register(method, f);
    };

    // ── 客户端 RPC 调用 ──
    network["Call"] = sol::overload(
        [](RpcCallPtr call, std::string method, uint64_t id, sol::variadic_args args) {
            gb::NetworkManager::Instance()->CallImpl(call, method, id, args);
        },
        [](RpcCallPtr call, Meta meta, sol::variadic_args args) {
            if (args.size() > 0)
            {
                std::vector<uint8_t> data = gb::msgpack::pack(args);
                WriteBuffer          write_buffer;
                write_buffer.Append((const char*)data.data(), data.size());
                ReadBufferPtr read_buffer(new ReadBuffer());
                write_buffer.SwapOut(read_buffer.get());
                gb::NetworkManager::Instance()->CallImpl(meta, call, read_buffer);
            }
            else
            {
                gb::NetworkManager::Instance()->CallImpl(meta, call);
            }
        });

    // ── RpcCall 用户类型 ──
    scriptPtr->new_usertype<RpcCall>("RpcCall",
        "new", sol::constructors<RpcCall>(),
        "SetSession", &RpcCall::SetSession,
        "SetCallBack", &RpcCall::SetCallBack<sol::function>,
        "SetTimeout", &RpcCall::SetTimeout,
        "Cancel", &RpcCall::Cancel,
        "SetId", &RpcCall::SetId,
        "GetId", &RpcCall::GetId);

    // ── RpcReply 用户类型 ──
    scriptPtr->new_usertype<RpcReply>("RpcReply",
        "new", sol::constructors<
            RpcReply(Meta&, const std::shared_ptr<Session>&),
            RpcReply(Meta&&, const std::shared_ptr<Session>&)>(),
        "Invoke", sol::overload(
            static_cast<void(RpcReply::*)(sol::variadic_args)>(&RpcReply::Invoke)));

    // ── rpc 表 ──
    scriptPtr->create_table("rpc");

    // ── rpc.Await 协程桥 ──
    // 从 Lua 协程中发起 RPC 调用，返回 (err_code, ...values)。
    // rpc.Await(method, id, setup, ...) -> err, result
    // setup 是可选函数 function(call)，用于在发送前配置 RpcCall
    // （例如 SetSession、SetTimeout、SetId、Cancel）。
    lua_State* L = scriptPtr->lua_state();
    luaL_dostring(L, R"(
        function rpc.Await(method, id, setup, ...)
            if id == nil then id = 0 end
            -- Lua 5.2+ 主线程调用 coroutine.running() 也返回协程（第二返回值 ismain=true），
            -- 只判 co 会让主线程误入下面的 net.Call，报出难以定位的 sol 重载错误。
            -- 与 redis/pg/nats/etcd 的 Await 桥保持同一口径。
            local co, ismain = coroutine.running()
            if not co or ismain then
                error("rpc.Await() must be called from a coroutine")
            end
            local args = { ... }
            local results = nil
            local yielded = false
            local call = RpcCall.new()
            if setup then
                setup(call)
            end
            call:SetCallBack(function(reply, err, ...)
                results = { err, ... }
                if yielded then
                    coroutine.resume(co)
                end
            end)
            net.Call(call, method, id, table.unpack(args))
            if results == nil then
                yielded = true
                coroutine.yield()
                yielded = false
            end
            return table.unpack(results)
        end
    )");
}

}
