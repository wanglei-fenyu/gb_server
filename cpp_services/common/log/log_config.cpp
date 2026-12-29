module;
#include <spdlog/spdlog.h>
#include <cstddef>
#include <memory>
#include <source_location>
#include <string>
#include <string_view>
#include <utility>
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <ctime>
#include <filesystem>

#include <asio.hpp>
#include <asio/error.hpp>
module gb.base.log;
import gb.base.config;
import gb.base.misc;

namespace gb::logcfg
{

namespace
{

std::string ToLower(std::string_view s)
{
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

bool ParseBool(std::string_view text, bool& out)
{
    const std::string v = ToLower(strutil::trim_view(text));
    if (v == "true" || v == "1")
    {
        out = true;
        return true;
    }
    if (v == "false" || v == "0")
    {
        out = false;
        return true;
    }
    return false;
}

} // namespace

bool ParseLevel(std::string_view text, spdlog::level::level_enum& out)
{
    const std::string v = ToLower(strutil::trim_view(text));
    if (v == "trace")       { out = spdlog::level::trace;    return true; }
    if (v == "debug")       { out = spdlog::level::debug;    return true; }
    if (v == "info")        { out = spdlog::level::info;     return true; }
    if (v == "warn" || v == "warning") { out = spdlog::level::warn; return true; }
    if (v == "error" || v == "err")    { out = spdlog::level::err;  return true; }
    if (v == "critical" || v == "crit") { out = spdlog::level::critical; return true; }
    if (v == "off")         { out = spdlog::level::off;      return true; }
    return false;
}

std::string LevelName(spdlog::level::level_enum lv)
{
    switch (lv)
    {
        case spdlog::level::trace:    return "trace";
        case spdlog::level::debug:    return "debug";
        case spdlog::level::info:     return "info";
        case spdlog::level::warn:     return "warn";
        case spdlog::level::err:      return "error";
        case spdlog::level::critical: return "critical";
        case spdlog::level::off:      return "off";
        default:                      return "unknown";
    }
}

std::string MakeLogStamp()
{
    // 编排脚本可为「一次启动的一整套服务」注入统一时间戳，避免各进程相差一两秒
    // 生成不同文件名；格式必须是 YYYYMMDD_HHMMSS，非法值直接忽略。
    const char* injected = std::getenv("GB_LOG_STAMP");
    if (injected)
    {
        const std::string s(injected);
        bool ok = s.size() == 15 && s[8] == '_';
        for (std::size_t i = 0; ok && i < s.size(); ++i)
            ok = (i == 8) || std::isdigit(static_cast<unsigned char>(s[i]));
        if (ok)
            return s;
    }

    const std::time_t now = std::time(nullptr);
    std::tm           tm{};
#ifdef _WIN32
    localtime_s(&tm, &now);
#else
    localtime_r(&now, &tm);
#endif
    char buf[32]{};
    std::strftime(buf, sizeof(buf), "%Y%m%d_%H%M%S", &tm);
    return std::string(buf);
}

std::string BuildLogFilePath(const std::string& dir, const std::string& service,
                             int instance, const std::string& stamp)
{
    std::string root = dir;
    while (!root.empty() && (root.back() == '/' || root.back() == '\\'))
        root.pop_back();
    std::replace(root.begin(), root.end(), '\\', '/');

    std::string safe;
    for (const char c : (service.empty() ? std::string("server") : service))
        safe += (std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-') ? c : '_';
    if (safe.empty())
        safe = "server";

    const std::string name = safe + std::to_string(instance) + "_" + stamp + ".log";
    return root.empty() ? (safe + "/" + name) : (root + "/" + safe + "/" + name);
}

std::string LogRootOverride()
{
    const char* v = std::getenv("GB_LOG_ROOT");
    return (v && *v) ? std::string(v) : std::string();
}

bool LoadOptions(const std::string& /*config_path*/,
                 const std::string& default_file_name,
                 GbLogOptions& out,
                 std::string& err)
{
    out = GbLogOptions{};
    const std::string default_file = default_file_name.empty() ? "test.log" : default_file_name;
    out.file_path = "logs/" + default_file;

    auto* loader = gb::config::ConfigLoader::Instance();
    if (!loader->Load(err))
        return false;

    auto get = [&](const char* path, std::string& val, bool& present) -> bool {
        present = loader->Has(path);
        if (!present)
            return true;
        return loader->GetString(path, val, err, false);
    };

    bool present = false;
    std::string val;
    if (get("log.level", val, present))
    {
        if (present && !val.empty())
        {
            spdlog::level::level_enum lv{};
            if (!ParseLevel(val, lv))
            {
                err = "config.yml: log.level 非法: \"" + val +
                      "\"（可选: trace/debug/info/warn/error/critical/off）";
                return false;
            }
            out.level = LevelName(lv);
        }
    }
    else return false;

    if (get("log.console", val, present))
    {
        if (present && !val.empty() && !ParseBool(val, out.console))
        {
            err = "config.yml: log.console 非法: \"" + val + "\"（应为 true/false）";
            return false;
        }
    }
    else return false;

    if (get("log.async", val, present))
    {
        if (present && !val.empty() && !ParseBool(val, out.async))
        {
            err = "config.yml: log.async 非法: \"" + val + "\"（应为 true/false）";
            return false;
        }
    }
    else return false;

    std::string dir = "logs";
    if (get("log.dir", val, present))
    {
        if (present)
        {
            if (val.empty() || val.find("..") != std::string::npos)
            {
                err = "config.yml: log.dir 非法: \"" + val + "\"";
                return false;
            }
            dir = val;
        }
    }
    else return false;

    std::string file = default_file;
    if (get("log.file", val, present))
    {
        if (present)
        {
            if (val.empty() || val.find('/') != std::string::npos ||
                val.find('\\') != std::string::npos || val.find("..") != std::string::npos)
            {
                err = "config.yml: log.file 非法: \"" + val + "\"（只允许纯文件名）";
                return false;
            }
            file = val;
        }
    }
    else return false;

    int mb = 0;
    if (!loader->GetInt("log.max_size_mb", mb, 1, 4096, err, false))
        return false;
    if (mb > 0)
        out.max_size_bytes = static_cast<std::size_t>(mb) * 1024ull * 1024ull;

    int files = 0;
    if (!loader->GetInt("log.max_files", files, 1, 100, err, false))
        return false;
    if (files > 0)
        out.max_files = static_cast<std::size_t>(files);

    while (!dir.empty() && (dir.back() == '/' || dir.back() == '\\'))
        dir.pop_back();
    out.log_dir   = dir;
    out.file_path = dir.empty() ? file : (dir + "/" + file);
    err.clear();
    return true;
}

bool SetRuntimeLevel(std::string_view level, std::string& err)
{
    spdlog::level::level_enum lv{};
    if (!ParseLevel(level, lv))
    {
        err = "无效的日志级别: \"" + std::string(level) +
              "\"（可选: trace/debug/info/warn/error/critical/off）";
        return false;
    }
    auto logger = spdlog::get(gb::log::kLoggerName);
    if (!logger)
        logger = spdlog::default_logger();
    if (!logger)
    {
        err = "日志器尚未初始化";
        return false;
    }
    logger->set_level(lv);
    return true;
}

std::string CurrentLevelName()
{
    auto logger = spdlog::get(gb::log::kLoggerName);
    if (!logger)
        logger = spdlog::default_logger();
    if (!logger)
        return "unknown";
    return LevelName(logger->level());
}

} // namespace gb::logcfg
