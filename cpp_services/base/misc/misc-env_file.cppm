// ============================================================================
// gb.base.misc : env_file — dotenv 文件解析声明
//   实现单元：env_file.cpp（module gb.base.misc;）
// ============================================================================
module;
#include <map>
#include <string>

export module gb.base.misc : env_file;
export {
// ============================================================================
// env_file — dotenv 文件解析（gb.base.misc : env_file）
//
// 规则（C++ 与 Go 服务实现完全一致）：
//   - 逐行读取，容忍 CRLF；空行与以 # 开头的行忽略
//   - 可选 "export " 前缀
//   - KEY=VALUE，等号两侧空白被剥离
//   - VALUE 可用成对单/双引号包裹；未加引号时忽略 " #" 之后的行尾注释
//   - KEY 只允许 [A-Za-z0-9_.]（项目内统一使用 GB_ / SVC_ 前缀）
//
// .env 是敏感信息的默认来源；进程环境变量优先级更高，可覆盖同名键（见 config_loader）。
// ============================================================================

namespace gb::config
{

using EnvMap = std::map<std::string, std::string>;

/// 读取 .env 文件。文件不存在时返回 false 且 err 带路径；
/// 解析错误（非法 key / 未闭合引号）同样返回 false 并带行号。
bool ReadEnvFile(const std::string& path, EnvMap& out, std::string& err);

/// 解析内存中的 dotenv 文本（供测试与 Go 侧语义对齐用）。
bool ParseEnvText(const std::string& text, EnvMap& out, std::string& err);

} // namespace gb::config
} // export
