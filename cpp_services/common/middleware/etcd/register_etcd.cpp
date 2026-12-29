module;
#include <source_location>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <cstdint>
#include <cstddef>
#include <sol/sol.hpp>
#include <lua.hpp>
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
import gb.middleware.etcd;
import gb.middleware.redis;
import gb.net.io;
import gb.runtime.worker;
import gb.script.core;
using namespace gb;

namespace
{

/// 错误码 → Lua 首参错误串（"" = 成功，对齐 redis/nats 回调约定）。
std::string EtcdErrMsg(int ec)
{
    if (ec == EtcdError::OK)
        return "";
    return "etcd error " + std::to_string(ec);
}

/// std::vector<std::string> → Lua table（1 起始下标）。
sol::table StringsToLua(sol::state_view lua, const std::vector<std::string>& strs)
{
    sol::table tbl = lua.create_table();
    for (size_t i = 0; i < strs.size(); ++i)
        tbl[i + 1] = strs[i];
    return tbl;
}

/// LeaseGrantResult → Lua table {error_code, lease_id, ttl}。
sol::table LeaseToLua(sol::state_view lua, const EtcdManager::LeaseGrantResult& r)
{
    sol::table tbl = lua.create_table();
    tbl["error_code"] = r.error_code;
    tbl["lease_id"]   = r.lease_id;
    tbl["ttl"]        = r.ttl;
    return tbl;
}

/// watch 事件列表 → Lua table（1 起始下标，元素为 {type, key, value, prev_value}）。
sol::table EventsToLua(sol::state_view lua, const std::vector<EtcdWatchEvent>& events)
{
    sol::table tbl = lua.create_table();
    for (size_t i = 0; i < events.size(); ++i)
    {
        sol::table ev = lua.create_table();
        ev["type"]       = static_cast<int>(events[i].type);
        ev["key"]        = events[i].key;
        ev["value"]      = events[i].value;
        ev["prev_value"] = events[i].prev_value;
        tbl[i + 1]       = ev;
    }
    return tbl;
}

// ── 每 Worker 的 watch 回调表 ────────────────────────────────────────────
// EtcdManager 把 watch 回调投递到发起 Watch 的 Worker 帧循环；
// Lua 回调函数归属该 Worker 的 Lua 状态，因此按 worker 线程 thread_local
// 存储（对齐 NATS 订阅的实现方式），保证回调始终在自己的 Lua 状态上执行。

struct EtcdWatchTLS
{
    std::unordered_map<int64_t, sol::main_function> watches;
};

EtcdWatchTLS& etcdWatchTls()
{
    static thread_local EtcdWatchTLS tls;
    return tls;
}

/// 在目标 Worker 线程执行（由 EtcdManager 保证投递线程）。
void DispatchWatchEvent(int64_t watch_id, int ec, const std::vector<EtcdWatchEvent>& events)
{
    auto& tls = etcdWatchTls();
    auto  it  = tls.watches.find(watch_id);
    if (it == tls.watches.end())
        return;   // 已取消 / 未注册

    if (ec != EtcdError::OK)
    {
        // watch 结束/出错 —— 自动注销并通知（Lua 侧不再收到事件）
        auto fn = std::move(it->second);
        tls.watches.erase(it);
        sol::state_view lua(fn.lua_state());
        fn(ec, sol::lua_nil);
        return;
    }

    sol::state_view lua(it->second.lua_state());
    it->second(ec, EventsToLua(lua, events));
}

} // namespace

void register_etcd(std::shared_ptr<Script>& scriptPtr)
{
    auto etcd = scriptPtr->create_table("etcd");

    // ── 连接 / 断开 ──────────────────────────
    etcd["Connect"] = [](const std::string& url) -> int {
        return EtcdManager::Instance()->Connect(url);
    };
    etcd["Disconnect"] = []() {
        EtcdManager::Instance()->Disconnect();
    };
    etcd["IsConnected"] = []() -> bool {
        return EtcdManager::Instance()->IsConnected();
    };

    // ── KV（异步回调风格，回调运行在发起调用的 Worker 线程）──
    // 回调首参为错误串："" 成功，否则错误描述。

    // AsyncPut(key, value, callback)
    // AsyncPut(key, value, lease_id, callback)
    etcd["AsyncPut"] = sol::overload(
        [](const std::string& key, const std::string& value, sol::main_function cb) {
            if (!cb.valid()) return;
            auto cb_ptr = std::make_shared<sol::main_function>(std::move(cb));
            EtcdManager::Instance()->AsyncPut(key, value,
                [cb_ptr](int ec) {
                    if (cb_ptr->valid())
                        (*cb_ptr)(EtcdErrMsg(ec));
                });
        },
        [](const std::string& key, const std::string& value, int64_t lease_id, sol::main_function cb) {
            if (!cb.valid()) return;
            auto cb_ptr = std::make_shared<sol::main_function>(std::move(cb));
            EtcdManager::Instance()->AsyncPut(key, value, lease_id,
                [cb_ptr](int ec) {
                    if (cb_ptr->valid())
                        (*cb_ptr)(EtcdErrMsg(ec));
                });
        });

    // AsyncAdd(key, value, callback)  —— 键已存在返回错误
    etcd["AsyncAdd"] = [](const std::string& key, const std::string& value, sol::main_function cb) {
        if (!cb.valid()) return;
        auto cb_ptr = std::make_shared<sol::main_function>(std::move(cb));
        EtcdManager::Instance()->AsyncAdd(key, value,
            [cb_ptr](int ec) {
                if (cb_ptr->valid())
                    (*cb_ptr)(EtcdErrMsg(ec));
            });
    };

    // AsyncModify(key, value, callback)  —— 键不存在返回错误
    etcd["AsyncModify"] = [](const std::string& key, const std::string& value, sol::main_function cb) {
        if (!cb.valid()) return;
        auto cb_ptr = std::make_shared<sol::main_function>(std::move(cb));
        EtcdManager::Instance()->AsyncModify(key, value,
            [cb_ptr](int ec) {
                if (cb_ptr->valid())
                    (*cb_ptr)(EtcdErrMsg(ec));
            });
    };

    // AsyncRm(key, callback)
    etcd["AsyncRm"] = [](const std::string& key, sol::main_function cb) {
        if (!cb.valid()) return;
        auto cb_ptr = std::make_shared<sol::main_function>(std::move(cb));
        EtcdManager::Instance()->AsyncRm(key,
            [cb_ptr](int ec) {
                if (cb_ptr->valid())
                    (*cb_ptr)(EtcdErrMsg(ec));
            });
    };

    // AsyncRmdir(key, recursive, callback)
    etcd["AsyncRmdir"] = [](const std::string& key, bool recursive, sol::main_function cb) {
        if (!cb.valid()) return;
        auto cb_ptr = std::make_shared<sol::main_function>(std::move(cb));
        EtcdManager::Instance()->AsyncRmdir(key, recursive,
            [cb_ptr](int ec) {
                if (cb_ptr->valid())
                    (*cb_ptr)(EtcdErrMsg(ec));
            });
    };

    // AsyncGet(key, callback)  —— callback(err, value)
    etcd["AsyncGet"] = [](const std::string& key, sol::main_function cb) {
        if (!cb.valid()) return;
        auto cb_ptr = std::make_shared<sol::main_function>(std::move(cb));
        EtcdManager::Instance()->AsyncGet(key,
            [cb_ptr](int ec, std::string value) {
                if (!cb_ptr->valid())
                    return;
                if (ec != EtcdError::OK)
                    (*cb_ptr)(EtcdErrMsg(ec), sol::lua_nil);
                else
                    (*cb_ptr)("", std::move(value));
            });
    };

    // AsyncLs(key, callback)  —— callback(err, keys_table)
    etcd["AsyncLs"] = [](const std::string& key, sol::main_function cb) {
        if (!cb.valid()) return;
        auto cb_ptr = std::make_shared<sol::main_function>(std::move(cb));
        EtcdManager::Instance()->AsyncLs(key,
            [cb_ptr](int ec, std::vector<std::string> keys) {
                if (!cb_ptr->valid())
                    return;
                if (ec != EtcdError::OK)
                {
                    (*cb_ptr)(EtcdErrMsg(ec), sol::lua_nil);
                    return;
                }
                sol::state_view lua(cb_ptr->lua_state());
                (*cb_ptr)("", StringsToLua(lua, keys));
            });
    };

    // ── 租约 ──────────────────────────────────────────
    // callback({error_code, lease_id, ttl})

    // AsyncLeaseGrant(ttl, callback)
    etcd["AsyncLeaseGrant"] = [](int ttl, sol::main_function cb) {
        if (!cb.valid()) return;
        auto cb_ptr = std::make_shared<sol::main_function>(std::move(cb));
        EtcdManager::Instance()->AsyncLeaseGrant(ttl,
            [cb_ptr](EtcdManager::LeaseGrantResult r) {
                if (!cb_ptr->valid())
                    return;
                sol::state_view lua(cb_ptr->lua_state());
                (*cb_ptr)(LeaseToLua(lua, r));
            });
    };

    // AsyncLeaseRevoke(lease_id, callback)
    etcd["AsyncLeaseRevoke"] = [](int64_t lease_id, sol::main_function cb) {
        if (!cb.valid()) return;
        auto cb_ptr = std::make_shared<sol::main_function>(std::move(cb));
        EtcdManager::Instance()->AsyncLeaseRevoke(lease_id,
            [cb_ptr](int ec) {
                if (cb_ptr->valid())
                    (*cb_ptr)(EtcdErrMsg(ec));
            });
    };

    // AsyncLeaseKeepAlive(ttl, callback)  —— 自动续约（ttl-1 秒一次），
    // KeepAlive 由 EtcdManager 持有，LeaseRevoke / Disconnect 时释放。
    etcd["AsyncLeaseKeepAlive"] = [](int ttl, sol::main_function cb) {
        if (!cb.valid()) return;
        auto cb_ptr = std::make_shared<sol::main_function>(std::move(cb));
        EtcdManager::Instance()->AsyncLeaseKeepAlive(ttl,
            [cb_ptr](EtcdManager::LeaseGrantResult r) {
                if (!cb_ptr->valid())
                    return;
                sol::state_view lua(cb_ptr->lua_state());
                (*cb_ptr)(LeaseToLua(lua, r));
            });
    };

    // ── Watch（监听）─────────────────────────────────────────
    // 回调运行在发起 Watch 的 Worker 帧循环：
    //   callback(err, events) —— err == 0 时 events 为事件表：
    //     { {type=, key=, value=, prev_value=}, ... }
    //   err != 0 表示 watch 结束/出错，回调后自动注销。
    // 返回 watch_id（>0 成功），CancelWatch 用同一 id 取消。

    etcd["Watch"] = [](const std::string& key, bool recursive, sol::main_function cb_fn) -> int64_t {
        if (!cb_fn.valid())
        {
            gb::log::Error(std::source_location::current(), "[Lua] etcd.Watch: empty callback");
            return -1;
        }
        int64_t watch_id = EtcdManager::Instance()->Watch(
            key, recursive, DispatchWatchEvent);
        if (watch_id > 0)
        {
            auto& tls = etcdWatchTls();
            tls.watches[watch_id] = std::move(cb_fn);
        }
        return watch_id;
    };

    etcd["WatchPrefix"] = [](const std::string& prefix, sol::main_function cb_fn) -> int64_t {
        if (!cb_fn.valid())
        {
            gb::log::Error(std::source_location::current(), "[Lua] etcd.WatchPrefix: empty callback");
            return -1;
        }
        int64_t watch_id = EtcdManager::Instance()->WatchPrefix(
            prefix, DispatchWatchEvent);
        if (watch_id > 0)
        {
            auto& tls = etcdWatchTls();
            tls.watches[watch_id] = std::move(cb_fn);
        }
        return watch_id;
    };

    etcd["CancelWatch"] = [](int64_t watch_id) {
        auto& tls = etcdWatchTls();
        tls.watches.erase(watch_id);
        EtcdManager::Instance()->CancelWatch(watch_id);
    };

    // ═══════════════════════════════════════════════════════════════════════
    // Lua 协程桥接 — etcd.Await(method, ...)
    //
    // 用法（必须在 coroutine 内）：
    //   local err, value = etcd.Await("Get", key)
    //   local err       = etcd.Await("Put", key, value)
    //   local err       = etcd.Await("Put", key, value, lease_id)
    //   local err       = etcd.Await("Add", key, value)
    //   local err       = etcd.Await("Modify", key, value)
    //   local err       = etcd.Await("Rm", key)
    //   local err       = etcd.Await("Rmdir", key, recursive)
    //   local err, keys = etcd.Await("Ls", key)
    //   local lease     = etcd.Await("LeaseGrant", ttl)      -- {error_code, lease_id, ttl}
    //   local lease     = etcd.Await("LeaseKeepAlive", ttl)
    //   local err       = etcd.Await("LeaseRevoke", lease_id)
    // ═══════════════════════════════════════════════════════════════════════

    lua_State* L = etcd.lua_state();
    luaL_dostring(L, R"(
        if not etcd.Await then
            function etcd.Await(method, ...)
                local co, ismain = coroutine.running()
                if not co or ismain then
                    error("etcd.Await() must be called from a coroutine")
                end

                local args = { ... }
                local results = nil
                local yielded = false

                local function cb(...)
                    results = { ... }
                    if yielded then
                        local ok, err = coroutine.resume(co)
                        if not ok then
                            error("etcd.Await() resume failed: " .. tostring(err))
                        end
                    end
                end

                args[#args + 1] = cb
                local async_fn = etcd["Async" .. method]
                if not async_fn then
                    error("Unknown async method: etcd.Async" .. method)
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

    gb::log::Info(std::source_location::current(), "ETCD Lua API registered (async + await)");
}
