module;
#include <exception>
#include <spdlog/spdlog.h>
#include <cstddef>
#include <memory>
#include <source_location>
#include <string>
#include <string_view>
#include <utility>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <spdlog/async.h>
#include <spdlog/async_logger.h>
#include <spdlog/details/thread_pool.h>
#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/sinks/daily_file_sink.h>
#include <spdlog/sinks/rotating_file_sink.h>
#include <spdlog/sinks/stdout_color_sinks.h>

#include <vector>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <asio.hpp>
#include <asio/error.hpp>
module gb.base.log;
import gb.base.log.net;

using namespace std;




static void NetlogToSpdlog(netlog::Level level, const char* msg, size_t len)
{
    auto logger = spdlog::get(gb::log::kLoggerName);
    if (!logger) return;
    spdlog::level::level_enum lv = spdlog::level::info;
    switch (level)
    {
        case netlog::Level::Trace: lv = spdlog::level::trace; break;
        case netlog::Level::Debug: lv = spdlog::level::debug; break;
        case netlog::Level::Info: lv = spdlog::level::info; break;
        case netlog::Level::Warning: lv = spdlog::level::warn; break;
        case netlog::Level::Error: lv = spdlog::level::err; break;
        case netlog::Level::Fatal: lv = spdlog::level::critical; break;
    }
    logger->log(lv, "{}", std::string_view(msg, len));
}

GbLog::GbLog()
	:m_bInit(false)
{

}

GbLog::~GbLog()
{
	if (m_bInit)
	{
		this->UnInit();
	}
}

bool GbLog::Init(const GbLogOptions& opts)
{
	if (m_bInit)
	{
		printf("It's already initialized\n");
		return false;
	}

	try
	{
		spdlog::level::level_enum lv = spdlog::level::info;
		if (!gb::logcfg::ParseLevel(opts.level, lv))
		{
			std::cout << "Log initialization failed: invalid level \"" << opts.level
			          << "\", fallback to info" << std::endl;
			lv = spdlog::level::info;
		}

		//sink容器
		std::vector<spdlog::sink_ptr> vecSink;

		//控制台
		if (opts.console)
		{
			const char* pFormat = "%^%Y-%m-%d %H:%M:%S.%e|t:%t|%s:%#|%v%$";
			auto console_sink = std::make_shared<spdlog::sinks::stdout_color_sink_mt>();
			console_sink->set_pattern(pFormat);
			vecSink.push_back(console_sink);
		}

		//文件（按大小轮转：max_size_bytes / max_files）
		if (opts.write_file)
		{
			std::error_code ec;
			std::filesystem::path fp(opts.file_path);
			if (fp.has_parent_path())
				std::filesystem::create_directories(fp.parent_path(), ec);

			const char* file_pattern = "[%l]|%Y-%m-%d %H:%M:%S.%e|t:%t|%s:%#|%v";
			auto        file_sink    = std::make_shared<spdlog::sinks::rotating_file_sink_mt>(
				opts.file_path, opts.max_size_bytes, opts.max_files);
			file_sink->set_pattern(file_pattern);
			vecSink.push_back(file_sink);
		}

		if (vecSink.empty())
		{
			std::cout << "Log initialization failed: no sink enabled (console=false and write_file=false)" << std::endl;
			return false;
		}

		//设置logger使用多个sink
		if (opts.async)//异步
		{
			spdlog::init_thread_pool(102400, 1);
			auto tp = spdlog::thread_pool();
			m_pLogger = std::make_shared<spdlog::async_logger>(gb::log::kLoggerName, begin(vecSink), end(vecSink), tp, spdlog::async_overflow_policy::block);
		}
		else//同步
		{
			m_pLogger = std::make_shared<spdlog::logger>(gb::log::kLoggerName, begin(vecSink), end(vecSink));
		}
		m_pLogger->set_level(lv);

		//遇到warn级别，立即flush到文件
		m_pLogger->flush_on(spdlog::level::warn);
		//定时flush到文件，每三秒刷新一次
		spdlog::flush_every(std::chrono::seconds(3));
		spdlog::drop(gb::log::kLoggerName);
		spdlog::register_logger(m_pLogger);

		//注册网络日志
		netlog::SetLogSink(&NetlogToSpdlog);
		m_bInit = true;
	}
	catch (const spdlog::spdlog_ex& ex)
	{
		std::cout << "Log initialization failed: " << ex.what() << std::endl;
		return false;
	}
	catch (const std::exception& ex)
	{
		std::cout << "Log initialization failed: " << ex.what() << std::endl;
		return false;
	}
	return true;
}

bool GbLog::Init(const char* nFileName, const int nMaxFileSize, const int nMaxFile,
	const OutMode outMode, const OutPosition outPos, const OutLevel outLevel)
{
	static const char* kLevelNames[] = { "trace", "debug", "info", "warn", "error", "critical", "off" };

	GbLogOptions opts;
	opts.file_path      = (nFileName && nFileName[0]) ? nFileName : "logs/test.log";
	opts.max_size_bytes = nMaxFileSize > 0 ? static_cast<std::size_t>(nMaxFileSize) : 10ull * 1024ull * 1024ull;
	opts.max_files      = nMaxFile > 0 ? static_cast<std::size_t>(nMaxFile) : 10;
	opts.async          = (outMode == ASYNC);
	opts.console        = (outPos & CONSOLE) != 0;
	opts.write_file     = (outPos & FILE) != 0;
	const int lv_index  = static_cast<int>(outLevel);
	opts.level          = (lv_index >= 0 && lv_index <= 6) ? kLevelNames[lv_index] : "trace";
	return Init(opts);
}

void GbLog::UnInit()
{
	m_bInit = false;
	m_pLogger.reset();
	spdlog::drop_all();
	spdlog::shutdown();
}
