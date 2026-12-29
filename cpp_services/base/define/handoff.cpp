module;
#include <atomic>
#include <coroutine>
#include <functional>
#include <source_location>
#include <utility>

module gb.base.handoff;
import gb.base.log;

namespace gb
{

namespace
{
std::atomic<const CoroRuntimeHooks*> g_coro_hooks{nullptr};

const CoroRuntimeHooks& DefaultCoroHooks()
{
    static const CoroRuntimeHooks kDefault{};
    return kDefault;
}
} // namespace

const CoroRuntimeHooks& GetCoroRuntimeHooks()
{
    const auto* p = g_coro_hooks.load(std::memory_order_acquire);
    return p ? *p : DefaultCoroHooks();
}

void SetCoroRuntimeHooks(CoroRuntimeHooks hooks)
{
    // 进程启动时注入一次；对象常驻到进程结束（避免并发读取期间释放竞争）。
    auto* p = new CoroRuntimeHooks(std::move(hooks));
    g_coro_hooks.store(p, std::memory_order_release);
}

CoroResumePoster CurrentCoroResumePoster()
{
    const auto& hooks = GetCoroRuntimeHooks();
    return hooks.current_poster ? hooks.current_poster() : CoroResumePoster{};
}

void ResumeCoroutine(std::coroutine_handle<> handle, CoroResumePoster poster)
{
    if (!handle)
        return;

    if (poster)
    {
        auto h = handle;
        if (poster([h]() { h.resume(); }))
            return;
        gb::log::Error(std::source_location::current(),
            "ResumeCoroutine: 回投发起 Worker 失败（Worker 已关停或队列过载），改为当前线程内联恢复协程");
    }
    handle.resume();
}

} // namespace gb
