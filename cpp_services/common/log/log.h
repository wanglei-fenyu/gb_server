#pragma once
// ============================================================================
// common/log/log.h — 日志接口与初始化
//
// S2 起日志调用不再使用 LOG_* 宏，改为导出函数模板 + std::source_location：
//     gb::log::Info(std::source_location::current(), "value={}", v);
// 保留原有行为：命名 logger 未创建时回退默认 logger；存在 trace 上下文时在消息前
// 加 "tid=<id>| " 前缀；记录调用位置（文件/行/函数）。
// ============================================================================
#include <spdlog/spdlog.h>
#include <cstddef>
#include <memory>
#include <source_location>
#include <string>
#include <string_view>
#include <utility>
#include "observability/trace.h"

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

/// 日志初始化选项（来自 server_config.xml <log .../> 或程序默认值）。
struct GbLogOptions
{
	std::string      file_path      = "logs/test.log";                  ///< 日志文件路径（支持相对/绝对）
	std::string      log_dir        = "logs";                            ///< config.yml 的 log.dir（日志根目录，相对项目根或绝对）
	std::string      level          = "info";                           ///< trace/debug/info/warn/error/critical/off
	bool             console        = true;                            ///< 是否同时输出到控制台
	bool             write_file     = true;                            ///< 是否写文件
	bool             async          = true;                            ///< 异步写日志
	std::size_t      max_size_bytes = 100ull * 1024ull * 1024ull;      ///< 单文件大小上限（轮转）
	std::size_t      max_files      = 10;                              ///< 轮转文件保留数量（不含当前文件）
};

class GbLog
{
public:
	//日志输出位置
	enum OutPosition {
		CONSOLE = 0x01,	//控制台
		FILE = 0X02,	//文件
		CONSOLE_AND_FILE = 0x03, //控制台+文件
	};

	enum OutMode {
		SYNC,	//同步模式
		ASYNC,	//异步模式
	};

	//日志输出等级
	enum OutLevel {
		LEVEL_TRACE = 0,
		LEVEL_DEBUG = 1,
		LEVEL_INFO = 2,
		LEVEL_WARN = 3,
		LEVEL_ERROR = 4,
		LEVEL_CRITI = 5,
		LEVEL_OFF = 6,
	};

public:
	GbLog();
	~GbLog();

	/// 推荐入口：按结构化选项初始化（级别非法时回退 info 并返回 false）。
	bool Init(const GbLogOptions& opts);

	/* 功能: 初始化日志通道（兼容旧签名）
	* @para[in] nFileName    : 日志存储路径			（支持相对路径和绝对路径）
	* @para[in] nMaxFileSize : 日志文件最大存储大小	（默认1024*1024*10）
	* @para[in] nMaxFile     : 最多存储多少个日志文件	（默认10，超过最大值则循环覆盖）
	* @para[in] outMode      : 日志输出模式			（同步、异步）
	* @para[in] outPos       : 日志输出位置			（控制台、文件、控制台+文件）
	* @para[in] outLevel     : 日志输出等级			（只输出>=等级的日志消息）
	*/
	bool Init(const char* nFileName, const int nMaxFileSize = 1024 * 1024 * 10, const int nMaxFile = 10,
		const OutMode outMode = SYNC, const OutPosition outPos = CONSOLE_AND_FILE, const OutLevel outLevel = LEVEL_TRACE);
	void UnInit();

private:

public:
	std::shared_ptr<spdlog::logger> m_pLogger;
	bool m_bInit;
};
