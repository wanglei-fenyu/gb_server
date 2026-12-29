// ============================================================================
// gb.base.ctrl : signal — SignalHandler 进程信号捕获
// ============================================================================
module;
#include <atomic>
#include <csignal>
#include <functional>
#if defined(_WIN32)
#include <winsock2.h>
#include <windows.h>
#endif

export module gb.base.ctrl : signal;
export {
namespace gb
{

class SignalHandler
{
public:
    enum class SignalType
    {
        SigInt,
        SigTerm,
    };

    using SignalCallback = std::function<void(SignalType)>;

public:
    SignalHandler() = default;
    ~SignalHandler();

    bool Initialize(SignalCallback callback);
    void Cleanup();

    static bool IsSignalReceived();

private:
#ifdef _WIN32
    static BOOL WINAPI ConsoleCtrlHandler(DWORD ctrl_type);
#else
    static void HandleSignal(int signal_num);
#endif

private:
    static std::atomic<bool> signal_received_;
    static std::atomic<bool> initialized_;
    static SignalCallback callback_;
};

}
} // export
