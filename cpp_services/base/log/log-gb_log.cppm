// ============================================================================
// gb.base.log : gb_log — GbLog 与 GbLogOptions（初始化/兼容旧接口）
// ============================================================================
module;
#include <spdlog/spdlog.h>
#include <cstddef>
#include <memory>
#include <source_location>
#include <string>

export module gb.base.log : gb_log;
import gb.base.trace;
export {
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
} // export
