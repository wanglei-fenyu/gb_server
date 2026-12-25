#pragma once
// 日志配置解析与运行时级别控制。
//
// server_config.xml 示例（属性均可省略，缺省取默认值）：
//   <log level="info" dir="log4" file="login.log"
//        console="true" async="true" max_size_mb="100" max_files="10"/>
//
// 未配置 <log> 节点时使用默认值；文件路径以资源根目录为基准。
#include "log/log.h"

#include <string>
#include <string_view>

namespace gb::logcfg
{

/// 解析日志级别名称（trace/debug/info/warn/warning/error/critical/off，忽略大小写与首尾空白）。
bool ParseLevel(std::string_view text, spdlog::level::level_enum& out);

/// 级别的规范小写名称（trace/debug/info/warn/error/critical/off）。
std::string LevelName(spdlog::level::level_enum lv);

/// 从 server_config.xml 读取 <log .../>。
/// - xml_path 不存在：返回 true 并用默认值（file = "log4/" + default_file_name）；
/// - 解析失败/属性非法：返回 false 并把原因写入 err。
bool LoadOptions(const std::string& xml_path,
                 const std::string& default_file_name,
                 GbLogOptions& out,
                 std::string& err);

/// 运行时修改全局日志级别（供 admin POST /admin/log/level 使用）；非法级别返回 false。
bool SetRuntimeLevel(std::string_view level, std::string& err);

/// 当前全局日志级别名称。
std::string CurrentLevelName();

} // namespace gb::logcfg
