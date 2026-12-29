module;
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <functional>
#include <memory>
#include <mutex>
#if defined(_WIN32)
#include <winsock2.h>
#include <windows.h>
#endif

#include <utility>
#include <asio.hpp>
#include <asio/error.hpp>
module gb.base.ctrl;

namespace gb
{

std::atomic<bool> SignalHandler::signal_received_{false};
std::atomic<bool> SignalHandler::initialized_{false};
SignalHandler::SignalCallback SignalHandler::callback_{};

SignalHandler::~SignalHandler()
{
    Cleanup();
}

bool SignalHandler::Initialize(SignalCallback callback)
{
    callback_ = std::move(callback);
    signal_received_.store(false);
    if (initialized_.exchange(true))
        return true;
#ifdef _WIN32
    if (!SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE))
    {
        initialized_.store(false);
        return false;
    }
#else
    std::signal(SIGPIPE, SIG_IGN);
    if (std::signal(SIGINT, HandleSignal) == SIG_ERR)
    {
        initialized_.store(false);
        return false;
    }
    if (std::signal(SIGTERM, HandleSignal) == SIG_ERR)
    {
        initialized_.store(false);
        return false;
    }
#endif
    return true;
}

void SignalHandler::Cleanup()
{
    if (!initialized_.exchange(false))
        return;
#ifdef _WIN32
    SetConsoleCtrlHandler(ConsoleCtrlHandler, FALSE);
#else
    std::signal(SIGINT, SIG_DFL);
    std::signal(SIGTERM, SIG_DFL);
#endif
    callback_ = {};
}

bool SignalHandler::IsSignalReceived()
{
    return signal_received_.load();
}

#ifdef _WIN32
BOOL WINAPI SignalHandler::ConsoleCtrlHandler(DWORD ctrl_type)
{
    if (ctrl_type == CTRL_C_EVENT || ctrl_type == CTRL_BREAK_EVENT || ctrl_type == CTRL_CLOSE_EVENT)
    {
        // 信号/控制台处理上下文禁止执行清理、加锁、日志或 Lua；
        // 只置原子标志，由主线程主循环感知后完成优雅关闭。
        signal_received_.store(true);
        return TRUE;
    }
    return FALSE;
}
#else
void SignalHandler::HandleSignal(int signal_num)
{
    (void)signal_num;
    // POSIX 信号处理函数只允许 async-signal-safe 操作：仅置原子标志
    signal_received_.store(true);
}
#endif

}
