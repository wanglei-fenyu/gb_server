// ============================================================================
// gb.base.log : config — gb::logcfg 日志配置解析、路径规则与运行时级别
// ============================================================================
module;
#include <spdlog/spdlog.h>
#include <source_location>
#include <string>
#include <string_view>

export module gb.base.log : config;
import gb.base.trace;
import :gb_log;
export {
// 日志配置解析、日志路径规则与运行时级别控制。
//
// resource/config/config.yml 示例（属性均可省略，缺省取默认值）：
//   log: { level: info, dir: logs, console: true, async: true,
//          max_size_mb: 100, max_files: 10 }
//
// 所有服务（C++ / Go）共用同一套落盘规则：
//   <log 根目录>/<service>/<service><instance>_<YYYYMMDD_HHMMSS>.log
// 例如 logs/game/game2_20261226_173000.log。根目录默认取自 log.dir（相对项目根），
// 进程环境变量 GB_LOG_ROOT 可覆盖，便于多套实例把日志统一收拢到项目根 logs/。


namespace gb::logcfg
{

/// 解析日志级别名称（trace/debug/info/warn/warning/error/critical/off，忽略大小写与首尾空白）。
bool ParseLevel(std::string_view text, spdlog::level::level_enum& out);

/// 级别的规范小写名称（trace/debug/info/warn/error/critical/off）。
std::string LevelName(spdlog::level::level_enum lv);

/// 生成本地时间戳 YYYYMMDD_HHMMSS，用作一次启动的日志文件名后缀。
/// 进程环境变量 GB_LOG_STAMP 为合法时间戳时优先采用（编排脚本统一注入）。
std::string MakeLogStamp();

/// 按统一规则拼日志路径：<dir>/<service>/<service><instance>_<stamp>.log。
/// dir 会去掉尾部斜杠；service 被限制为文件名安全字符；路径统一用 '/'。
std::string BuildLogFilePath(const std::string& dir, const std::string& service,
                             int instance, const std::string& stamp);

/// 进程环境变量 GB_LOG_ROOT（日志根目录覆盖），未设置时返回空串。
std::string LogRootOverride();

/// 从 config.yml 的 log: 段读取选项；解析失败/属性非法：返回 false 并把原因写入 err。
/// out.log_dir 保存 log.dir 的原始值，供调用方按统一规则生成最终路径。
bool LoadOptions(const std::string& config_path,
                 const std::string& default_file_name,
                 GbLogOptions& out,
                 std::string& err);

/// 运行时修改全局日志级别（供 admin POST /admin/log/level 使用）；非法级别返回 false。
bool SetRuntimeLevel(std::string_view level, std::string& err);

/// 当前全局日志级别名称。
std::string CurrentLevelName();

} // namespace gb::logcfg
} // export
