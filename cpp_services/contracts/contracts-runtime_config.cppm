// ============================================================================
// gb.contracts : runtime_config — 运行期配置结构（service_types/blacklist/heartbeat/worker 等）
// ============================================================================
module;
#include <cstdint>
#include <map>
#include <string>
#include <set>

export module gb.contracts : runtime_config;
import gb.base.config;
import gb.base.misc;
export {
// ============================================================================
// contracts/runtime_config.h — 新增配置段的结构化读取（C++ 侧）
//
// 只解析 config.yml 里的纯结构段（service_types / blacklist /
// heartbeat / player_route / worker / thread_pool / virtual_nodes），不做 ${KEY} 展开：这些段不含敏感信息，
// 展开工作由 ConfigLoader 负责其余部分。消息编号与段位路由统一由 message_ids.yml 提供。
// 分组不再写在配置里：game/gateway 实例用启动参数 -g <组号>、-w <权重> 声明身份，
// 当前有哪些组、每组权重由 db 从 etcd 在线实例实时聚合。
// 职责单一：文件 → 结构体 + 校验；不连网络、不碰 etcd / NATS。
// ============================================================================

namespace gb::config
{

struct BlacklistDef
{
    std::set<uint32_t> types;
    std::set<int>      segments;
};

struct HeartbeatDef
{
    int client_interval_sec{10};
    int miss{3};
    int idle_timeout_sec{45};
    int ka_idle_sec{30};
    int ka_interval_sec{10};
    int ka_count{3};
};

struct PlayerRouteDef
{
    int         ttl_sec{604800}; // 兜底 TTL（7 天）；下线时 gateway 发 MT_Route_Del 主动删除
    std::string pick_strategy{"consistent_hash"};
    int         load_report_interval_sec{5};
    int         capacity_per_game{1000};
};

struct RuntimeConfig
{
    // message_stride / 段位路由由 message_ids.yml 唯一提供（MessageCatalog），
    // 这里不再重复配置，避免两份事实漂移。
    // virtual_nodes 是一致性 hash 的静态精度系数，只在 config.yml 配一份（db 的 PlayerPicker 用）。
    int                   virtual_nodes{64};
    /// service_types 的 name → app_type 反查表（网关把清单里的 app 名换成 APP_TYPE 数字）。
    std::map<std::string, int> app_type_by_name;
    BlacklistDef          blacklist;
    HeartbeatDef          heartbeat;
    PlayerRouteDef        player_route;
    /// 每类服务的 Normal Worker 数量（config.yml 的 worker: 段，键为服务名，缺省 1）。
    std::map<std::string, int> workers;
    /// 各服务的抢占式线程池线程数（config.yml 的 thread_pool: 段，键为服务名，
    /// 值 0..64；未列出的服务不启动线程池）。
    std::map<std::string, int> thread_pool_sizes;

    /// 服务名反查 APP_TYPE；未登记返回 0。
    int AppTypeOf(const std::string& service) const;
    /// 已登记的服务名集合（供 MessageCatalog::ValidateRoutes 核对 app 字段）。
    std::set<std::string> ServiceNames() const;
    /// 某类服务配置的 Worker 数；未配置返回 1。
    int WorkerCountOf(const std::string& service) const;
    /// 某类服务配置的抢占式线程池线程数；未配置或 0 返回 0（不启动）。
    int ThreadPoolSizeOf(const std::string& service) const;
    /// 构造某组某实例 game 的专属 NATS 通道前缀。
    static std::string GameSubject(int group, int instance);
};

/// 从 config.yml 加载上述结构段并校验；失败返回 false，err 含具体路径与原因。
bool LoadRuntimeConfig(const std::string& yml_path, RuntimeConfig& out, std::string& err);

} // namespace gb::config
} // export
