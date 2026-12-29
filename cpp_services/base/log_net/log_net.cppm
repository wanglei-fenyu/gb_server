// ============================================================================
// gb.base.log.net — 由 gb_base 原头文件合并而来（S4 模块化）
// 源：log/net_log_help.h（现 base/log_net/log_net.cppm，模块 gb.base.log.net）
// ============================================================================
module;
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <format>
#include <stdexcept>
#include <string>
#include <string_view>

export module gb.base.log.net;
export {
// ============================================================================
// cpp_services/base/log_net/log_net.cppm — 网络层轻量日志（可注入 Sink）
//
// S2 起不再导出 NET_LOG_*/NET_CHECK* 宏，改为 netlog 命名空间中的函数模板：
//     netlog::info("frame size={}", n);
//     netlog::check(a == b, "a == b");
// 行为与原宏一致：格式化正文交给进程级 Sink；Fatal 级别记录后抛异常。
// ============================================================================

namespace netlog
{

//------------------------------------------------------------
// 日志级别
//------------------------------------------------------------
enum class Level : uint8_t
{
    Trace,
    Debug,
    Info,
    Warning,
    Error,
    Fatal
};

//------------------------------------------------------------
// 日志 Sink（可注入）
// ⚠️ 函数指针，保证 DLL ABI 安全
//------------------------------------------------------------
using LogSink = void (*)(Level level, const char* msg, size_t len);

//------------------------------------------------------------
// 默认 Sink（兜底，不建议生产用）
//------------------------------------------------------------
inline void DefaultLogSink(Level, const char* msg, size_t len)
{
    fwrite(msg, 1, len, stderr);
    fputc('\n', stderr);
}

//------------------------------------------------------------
// 当前 Sink（进程级）
//------------------------------------------------------------
inline LogSink& GetLogSink()
{
    static LogSink sink = &DefaultLogSink;
    return sink;
}

//------------------------------------------------------------
// 对外注入接口（EXE / 宿主调用）
//------------------------------------------------------------
inline void SetLogSink(LogSink sink)
{
    GetLogSink() = sink ? sink : &DefaultLogSink;
}

//------------------------------------------------------------
// 时间格式化：YYYY-MM-DD HH:MM:SS.mmm
//------------------------------------------------------------
inline std::string GetCurrentTime()
{
    using namespace std::chrono;

    auto now = system_clock::now();
    auto ms  = duration_cast<milliseconds>(
                  now.time_since_epoch()) %
        1000;
    auto tt = system_clock::to_time_t(now);

    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &tt);
#else
    localtime_r(&tt, &tm);
#endif

    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm);

    return std::format("{}.{:03d}", buf, ms.count());
}

//------------------------------------------------------------
// 日志实现（核心）
//------------------------------------------------------------
template <typename... Args>
inline void logImpl(
    Level                       level,
    std::format_string<Args...> fmt,
    Args&&... args)
{
    static constexpr const char* kLevelName[] = {
        "TRACE", "DEBUG", "INFO", "WARN", "ERROR", "FATAL"};

    // 格式化正文
    std::string body = std::format(
        fmt, std::forward<Args>(args)...);

    // 拼完整日志行
    std::string line = std::format(
        //"[{}][{}] {}",
        //GetCurrentTime(),
        //kLevelName[static_cast<uint8_t>(level)],
        "{}",
        body);

    // 输出（由宿主决定）
    auto sink = GetLogSink();
    sink(level, line.c_str(), line.size());

    if (level == Level::Fatal)
        throw std::runtime_error(body);
}

//------------------------------------------------------------
// 各级别日志（原 NET_LOG_* 宏）
//------------------------------------------------------------
template <typename... Args>
inline void trace(std::format_string<Args...> fmt, Args&&... args)
{
    logImpl(Level::Trace, fmt, std::forward<Args>(args)...);
}

template <typename... Args>
inline void debug(std::format_string<Args...> fmt, Args&&... args)
{
    logImpl(Level::Debug, fmt, std::forward<Args>(args)...);
}

template <typename... Args>
inline void info(std::format_string<Args...> fmt, Args&&... args)
{
    logImpl(Level::Info, fmt, std::forward<Args>(args)...);
}

template <typename... Args>
inline void warn(std::format_string<Args...> fmt, Args&&... args)
{
    logImpl(Level::Warning, fmt, std::forward<Args>(args)...);
}

template <typename... Args>
inline void error(std::format_string<Args...> fmt, Args&&... args)
{
    logImpl(Level::Error, fmt, std::forward<Args>(args)...);
}

template <typename... Args>
inline void fatal(std::format_string<Args...> fmt, Args&&... args)
{
    logImpl(Level::Fatal, fmt, std::forward<Args>(args)...);
}

//------------------------------------------------------------
// 条件断言（原 NET_CHECK / NET_CHECK_LE 等宏）
// 条件不成立时按 Error 级别记录表达式文本
//------------------------------------------------------------
inline void check(bool cond, std::string_view expr)
{
    if (!cond)
        logImpl(Level::Error, "CHECK failed: {}", expr);
}

} // namespace netlog
} // export
