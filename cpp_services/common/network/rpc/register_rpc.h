#include "gb_base_prelude.h"
import gb.script.core;

#pragma once
#include <sol/sol.hpp>
#include <lua.hpp>
#include "worker/worker_manager.h"
#include <memory>

namespace gb {/// 把 sol::function 从协程的 lua_State 迁移到 Worker 的主 lua_State。
/// 防止协程内捕获的回调稍后在 Worker 线程触发时产生冲突
/// （coroutine.yield/resume 不兼容）。
/// 与 register_redis.cpp 中 redis 的 LuaCbBridge 模式互为镜像。
inline sol::function BridgeCallback(sol::function func)
{
    auto worker = WorkerManager::Instance()->GetCurWorker();
    if (!worker)
        return func;
    lua_State* main_L = worker->GetScript()->lua_state();
    lua_State* cb_L   = func.lua_state();
    if (!main_L || !cb_L || main_L == cb_L)
        return func;
    func.push();
    lua_xmove(cb_L, main_L, 1);
    sol::function main_func(main_L, lua_gettop(main_L));
    lua_pop(main_L, 1);
    return main_func;
}

/// 注册 RPC Lua 绑定（net.Register、net.Call、RpcCall、RpcReply、net.Await）。
/// 必须在 register_net() 创建全局 "net" 表之后调用。
void RegisterRpcLua(std::shared_ptr<Script>& scriptPtr);

}
