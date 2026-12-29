// ============================================================================
// gb.base.log : log — gb::log 日志函数模板与 Check
// ============================================================================
module;
#include <spdlog/spdlog.h>
#include <memory>
#include <source_location>
#include <string>
#include <string_view>

export module gb.base.log : core;
import gb.base.trace;
export {
// ============================================================================
// common/log/log.h — 日志接口与初始化
//
// S2 起日志调用不再使用 LOG_* 宏，改为导出函数模板 + std::source_location：
//     gb::log::Info(std::source_location::current(), "value={}", v);
// 保留原有行为：命名 logger 未创建时回退默认 logger；存在 trace 上下文时在消息前
// 加 "tid=<id>| " 前缀；记录调用位置（文件/行/函数）。
// ============================================================================

namespace gb::log
{

/// 命名 logger 名称（spdlog::get / spdlog::drop 用）
inline constexpr const char* kLoggerName = "multi_sink";

/// 命名 logger 尚未由 GbLog::Init 创建时（如单测无头子进程、启动早期日志）
/// 回退到 spdlog 默认 logger，避免空指针解引用崩溃
inline std::shared_ptr<spdlog::logger> Logger()
{
    auto logger = spdlog::get(kLoggerName);
    return logger ? logger : spdlog::default_logger();
}

namespace detail
{
// 统一的日志写入：存在 trace 上下文时在消息前加 "tid=<id>| " 前缀。
// 前缀在调用线程完成格式化，异步 logger 切到后台线程写盘后仍保留正确的 trace_id。
template <typename... Args>
inline void Write(spdlog::level::level_enum lvl,
                  const std::source_location& loc,
                  spdlog::format_string_t<Args...> fmt,
                  Args&&... args)
{
    auto logger = Logger();
    if (!logger)
        return;
    spdlog::source_loc sl{loc.file_name(), static_cast<int>(loc.line()), loc.function_name()};
    const std::string& tid = gb::trace::Current();
    if (tid.empty())
        logger->log(sl, lvl, fmt, std::forward<Args>(args)...);
    else
        logger->log(sl, lvl, "tid={}| {}", tid, spdlog::fmt_lib::format(fmt, std::forward<Args>(args)...));
}
} // namespace detail

template <typename... Args>
inline void Trace(const std::source_location& loc, spdlog::format_string_t<Args...> fmt, Args&&... args)
{
    detail::Write(spdlog::level::trace, loc, fmt, std::forward<Args>(args)...);
}

template <typename... Args>
inline void Debug(const std::source_location& loc, spdlog::format_string_t<Args...> fmt, Args&&... args)
{
    detail::Write(spdlog::level::debug, loc, fmt, std::forward<Args>(args)...);
}

template <typename... Args>
inline void Info(const std::source_location& loc, spdlog::format_string_t<Args...> fmt, Args&&... args)
{
    detail::Write(spdlog::level::info, loc, fmt, std::forward<Args>(args)...);
}

template <typename... Args>
inline void Warn(const std::source_location& loc, spdlog::format_string_t<Args...> fmt, Args&&... args)
{
    detail::Write(spdlog::level::warn, loc, fmt, std::forward<Args>(args)...);
}

template <typename... Args>
inline void Error(const std::source_location& loc, spdlog::format_string_t<Args...> fmt, Args&&... args)
{
    detail::Write(spdlog::level::err, loc, fmt, std::forward<Args>(args)...);
}

template <typename... Args>
inline void Criti(const std::source_location& loc, spdlog::format_string_t<Args...> fmt, Args&&... args)
{
    detail::Write(spdlog::level::critical, loc, fmt, std::forward<Args>(args)...);
}

/// 条件日志（原 LOG_IF）：条件成立时按 Error 级别输出
template <typename... Args>
inline void LogIf(bool cond,
                  const std::source_location& loc,
                  spdlog::format_string_t<Args...> fmt,
                  Args&&... args)
{
    if (cond)
        detail::Write(spdlog::level::err, loc, fmt, std::forward<Args>(args)...);
}

/// 断言式日志（原 CHECK）：条件不成立时按 Error 级别记录表达式文本与调用位置
inline void Check(bool cond, std::string_view expr, const std::source_location& loc)
{
    if (!cond)
        detail::Write(spdlog::level::err, loc, "CHECK failed: {}", expr);
}

} // namespace gb::log
} // export
