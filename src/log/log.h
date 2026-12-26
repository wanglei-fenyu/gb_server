#pragma once
#include <spdlog/spdlog.h>
#include <stdarg.h>
#include <cstddef>
#include <string>
#include <utility>
#include "observability/trace.h"

//日志名称
#define LOG_NAME "multi_sink"
// 命名 logger 尚未由 GbLog::Init 创建时（如单测无头子进程、启动早期日志）
// 回退到 spdlog 默认 logger，避免空指针解引用崩溃
inline std::shared_ptr<spdlog::logger> GbGetLoggerInstance()
{
    auto logger = spdlog::get(LOG_NAME);
    return logger ? logger : spdlog::default_logger();
}
#define LOGGER_INSTANCE() GbGetLoggerInstance()

// 统一的日志调用入口：存在 trace 上下文时在消息前加 "tid=<id>| " 前缀。
// 前缀在调用线程完成格式化，异步 logger 切到后台线程写盘后仍保留正确的 trace_id。
namespace gb::log_detail
{
template <typename... Args>
inline void LogCall(const std::shared_ptr<spdlog::logger>& logger,
                    spdlog::level::level_enum lvl,
                    const spdlog::source_loc& loc,
                    spdlog::format_string_t<Args...> fmt,
                    Args&&... args)
{
    if (!logger)
        return;
    const std::string& tid = gb::trace::Current();
    if (tid.empty())
        logger->log(loc, lvl, fmt, std::forward<Args>(args)...);
    else
        logger->log(loc, lvl, "tid={}| {}", tid, spdlog::fmt_lib::format(fmt, std::forward<Args>(args)...));
}
} // namespace gb::log_detail

#define GB_LOG_CALL(lvl, ...) \
    ::gb::log_detail::LogCall(LOGGER_INSTANCE(), lvl, ::spdlog::source_loc{__FILE__, __LINE__, SPDLOG_FUNCTION}, __VA_ARGS__)

#define LOG_TRACE(...)    GB_LOG_CALL(spdlog::level::trace, __VA_ARGS__)
#define LOG_DEBUG(...)    GB_LOG_CALL(spdlog::level::debug, __VA_ARGS__)
#define LOG_INFO(...)     GB_LOG_CALL(spdlog::level::info, __VA_ARGS__)
#define LOG_WARN(...)     GB_LOG_CALL(spdlog::level::warn, __VA_ARGS__)
#define LOG_ERROR(...)    GB_LOG_CALL(spdlog::level::err, __VA_ARGS__)
#define LOG_CRITI(...)    GB_LOG_CALL(spdlog::level::critical, __VA_ARGS__)

#define LOG_IF(condition, ...)                 \
    do {                                       \
        if (condition) LOG_ERROR(__VA_ARGS__); \
    } while (0)

// #ifndef 保护：避免与 Catch2（catch_test_macros.hpp 也定义 CHECK）宏重定义冲突
#ifndef CHECK
#define CHECK(expression) \
    LOG_IF(!(expression), "CHECK failed: " #expression)
#endif

#define CHECK_EQ(a, b) LOG_IF((a) != (b), "CHECK_EQ failed: {} != {}", (a), (b))
#define CHECK_NE(a, b) LOG_IF((a) == (b), "CHECK_NE failed: {} == {}", (a), (b))
#define CHECK_LT(a, b) LOG_IF((a) >= (b), "CHECK_LT failed: {} >= {}", (a), (b))
#define CHECK_LE(a, b) LOG_IF((a) > (b), "CHECK_LE failed: {} >  {}", (a), (b))
#define CHECK_GT(a, b) LOG_IF((a) <= (b), "CHECK_GT failed: {} <= {}", (a), (b))
#define CHECK_GE(a, b) LOG_IF((a) < (b), "CHECK_GE failed: {} <  {}", (a), (b))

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
