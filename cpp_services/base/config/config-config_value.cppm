// ============================================================================
// gb.base.config : config_value — 配置值解析与集群命名规则
// ============================================================================
module;
#include <string>
#include <string_view>

export module gb.base.config : config_value;
import gb.base.misc;
export {
namespace gb::config
{

/// 解析普通配置值（允许字面量为空；env:/file: 解析失败或为空返回 false）。
bool ResolveValue(std::string_view raw, std::string& out, std::string& err);

/// 解析密钥类配置值（密码、token 等）：在 ResolveValue 基础上，结果为空也视为失败。
bool ResolveSecret(std::string_view raw, std::string& out, std::string& err);

// ---- 集群标识（多集群隔离）----
// 单一环境变量 GB_CLUSTER 决定集群名，config.yml 用 cluster: "${GB_CLUSTER}" 引用。
// 规则：^[a-z][a-z0-9_]{0,30}$（纯数字/大写/含 . * > 与空白均非法），
// 且不得为 NATS 保留词 broadcast / group / all；失败时 err 填具体原因。
bool IsValidClusterName(std::string_view name, std::string& err);

/// 当前进程集群标识：已加载配置时取 config.yml 的 cluster；
/// 未加载配置时回退进程环境变量 GB_CLUSTER，再回退 "default"（仅测试/工具环境）。
std::string ClusterName();

/// 把逻辑 NATS subject 转成线上 wire subject：`<cluster>.<subject>`。
/// `_INBOX` 开头（请求回复收件箱）与空串原样返回。
std::string ClusterSubject(const std::string& subject);

/// 把逻辑队列组名转成线上 wire 队列组：`<cluster>-<queue>`；空串原样返回。
std::string ClusterQueue(const std::string& queue);

/// 拼接集群作用域前缀：`<cluster><sep><suffix>`
/// 例：ClusterScoped("slices") → "<cluster>:slices"；ClusterScoped("game", '_') → "<cluster>_game"。
std::string ClusterScoped(const std::string& suffix, char sep = ':');

} // namespace gb::config
} // export
