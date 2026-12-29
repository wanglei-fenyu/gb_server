module;

#include <source_location>
#include <memory>
#include <cstdint>
#include <sol/sol.hpp>
#include <asio.hpp>
#include <asio/error.hpp>
module gb.assembly.script;
import gb.base.log;
import gb.base.timer;
import gb.runtime.worker;
import gb.script.core;
using namespace gb;

void register_timer(std::shared_ptr<Script>& scriptPtr)
{
    auto timer_table = scriptPtr->create_table("timer");

    timer_table["Register"] = [](long long milliseconds, sol::main_function callback, bool loop) -> long long {
        auto worker = WorkerManager::Instance()->GetCurWorker();
        if (!worker)
        {
            gb::log::Error(std::source_location::current(), "[Lua] timer.Register failed: no current worker");
            return -1;
        }
        auto& timer_mgr = worker->GetTimerManager();
        if (!timer_mgr)
        {
            gb::log::Error(std::source_location::current(), "[Lua] timer.Register failed: no timer manager");
            return -1;
        }

        // 用 shared_ptr 让回调知道自己的 timer_id
        // （避免 Lua upvalue 捕获问题——闭包可能捕获到 nil）
        auto id_holder = std::make_shared<int64_t>(0);
        auto timer_id = timer_mgr->RegisterTimer(static_cast<int64_t>(milliseconds), [callback, id_holder]() {
            auto result = callback(static_cast<long long>(*id_holder));
            if (!result.valid())
            {
                sol::error err = result;
                gb::log::Error(std::source_location::current(), "[Lua] timer callback error: {}", err.what());
            }
        }, loop, worker->GetLuaGeneration());

        *id_holder = timer_id;
        return static_cast<long long>(timer_id);
    };

    timer_table["RegisterSystem"] = [](long long milliseconds, sol::main_function callback, bool loop) -> long long {
        auto worker = WorkerManager::Instance()->GetCurWorker();
        if (!worker)
        {
            gb::log::Error(std::source_location::current(), "[Lua] timer.RegisterSystem failed: no current worker");
            return -1;
        }
        auto& timer_mgr = worker->GetTimerManager();
        if (!timer_mgr)
        {
            gb::log::Error(std::source_location::current(), "[Lua] timer.RegisterSystem failed: no timer manager");
            return -1;
        }

        auto id_holder = std::make_shared<int64_t>(0);
        auto timer_id = timer_mgr->RegisterSystemTimer(static_cast<int64_t>(milliseconds), [callback, id_holder]() {
            auto result = callback(static_cast<long long>(*id_holder));
            if (!result.valid())
            {
                sol::error err = result;
                gb::log::Error(std::source_location::current(), "[Lua] timer callback error: {}", err.what());
            }
        }, loop, worker->GetLuaGeneration());

        *id_holder = timer_id;
        return static_cast<long long>(timer_id);
    };

    timer_table["UnRegister"] = [](long long timer_id) {
        auto worker = WorkerManager::Instance()->GetCurWorker();
        if (!worker)
        {
            gb::log::Error(std::source_location::current(), "[Lua] timer.UnRegister failed: no current worker");
            return;
        }
        auto& timer_mgr = worker->GetTimerManager();
        if (!timer_mgr)
        {
            gb::log::Error(std::source_location::current(), "[Lua] timer.UnRegister failed: no timer manager");
            return;
        }
        timer_mgr->UnRegisterTimer(static_cast<int64_t>(timer_id));
    };
}
