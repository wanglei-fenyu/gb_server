// ============================================================================
// gb.middleware.etcd : registry — 服务实例结构、注册缓存与 ServiceRegistry
// ============================================================================
module;
#include <cstddef>
#include <source_location>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include <utility>

export module gb.middleware.etcd : registry;
import gb.base.define;
import gb.base.handoff;
import gb.base.log;
import gb.base.metrics;
import gb.base.misc;
import gb.net.base;
import :manager;
export {
// ============================================================================
// cpp_services/component/middleware/etcd/etcd-registry.cppm — 结构化服务注册与发现缓存
//
// etcd 键约定（与 Go 侧 internal/common/etcdclient/registry.go 共用同一契约）：
//   /<cluster>/services/<name>/<instance>            → ServiceInstance JSON（必有）
//   /<cluster>/groups/<group>/<name>/<instance>      → 同上（仅 game/gateway：group >= 0 时附加，便于按组发现）
// cluster 由单一环境变量 GB_CLUSTER 驱动（config.yml 的 cluster），Windows / Linux 各用各的命名空间。
//   group 由进程启动参数 -g 指定（默认 1），不再从 config.yml groups 段读。
// 注册值由 C++ / Go 共用：字段名/顺序与本结构一致，C++ glaze 与 Go encoding/json
// 都写出全部 11 个字段（不省略空值），保证任一侧都能解码另一侧写出的值。
// 字段填充规则（两侧一致）：地址一律 <advertise_ip>:<port>，按 service_types.kinds
// 填对应的 tcp_addr / kcp_addr / http_addr / admin_addr，没有该类端点就留空串；Go 无独立
// admin 端口时 admin_addr 与 http_addr 同值；capacity 仅 game 填 capacity_per_game，
// weight 仅 game 填启动参数 -w（默认 1），其它服务为 0；load 仅 game 上报。
//
// 分层：键/JSON/缓存是纯逻辑（可单测）；ServiceRegistry 只负责用 EtcdManager
// 发起 lease + keepalive + put，不承载业务。
// ============================================================================

// glaze 反射要求外部链接（与 db_server 的 LoginBody 一致），故放全局命名空间。
struct GbServiceInstance
{
    std::string service;
    int         app_type{0};
    int         instance{0};
    int         group{0};
    std::string tcp_addr;
    std::string kcp_addr;
    std::string http_addr;
    std::string admin_addr;
    int         load{0};
    int         capacity{0};
    int         weight{0};
};

namespace gb
{

using ServiceInstance = ::GbServiceInstance;

/// 集群内服务主键前缀：/<cluster>/services/
std::string ServiceKeyPrefix(const std::string& cluster);
/// 集群内分组键前缀：/<cluster>/groups/
std::string GroupKeyPrefix(const std::string& cluster);

std::string ServiceKey(const std::string& cluster, const std::string& service, int instance);
/// 按服务发现全部实例（不限组）的 watch 前缀：/<cluster>/services/<service>/
std::string ServicePrefix(const std::string& cluster, const std::string& service);
std::string GroupKey(const std::string& cluster, int group, const std::string& service, int instance);
/// 按组发现某服务的 watch 前缀：/<cluster>/groups/<group>/<service>/
std::string GroupServicePrefix(const std::string& cluster, int group, const std::string& service);

/// 本实例需要写入的键：主键必有，group >= 0 时附加组键；group < 0 表示未分组，
/// 不写组键以免产生 /<cluster>/groups/-1/... 脏键。与 Go InstanceKeys 语义一致。
std::vector<std::string> RegistrationKeys(const std::string& cluster, const ServiceInstance& inst);

bool EncodeServiceInstance(const ServiceInstance& in, std::string& out);
bool DecodeServiceInstance(const std::string& json, ServiceInstance& out);

/// 发现缓存：接收 etcd watch 的 put/delete 事件，维护内存快照。
/// 纯逻辑、单线程调用（由发起 Watch 的 Worker 帧循环驱动），无锁、可单测。
class RegistryCache
{
public:
    void ApplyPut(const std::string& key, const std::string& value);
    void ApplyDelete(const std::string& key);
    void Clear();

    /// 同组且健康的 game 实例（按 group/instance 排序）。
    std::vector<ServiceInstance> HealthyGames(int group) const;
    /// 同组且健康的 gateway 实例。
    std::vector<ServiceInstance> HealthyGateways(int group) const;
    std::vector<ServiceInstance> All() const;
    std::size_t                  Size() const { return entries_.size(); }

private:
    std::vector<std::pair<std::string, ServiceInstance>> entries_;
};

/// 服务注册器：Connect → lease+keepalive → put 结构化 value。
/// 回调由 EtcdManager 在发起调用的 Worker 线程执行；失败写日志并返回 false。
class ServiceRegistry
{
public:
    struct Options
    {
        std::string etcd_url;
        int         ttl_sec{10};
        /// 集群标识（GB_CLUSTER）：决定注册键前缀 /<cluster>/...
        std::string cluster;
    };

    ~ServiceRegistry();

    /// 连接 etcd 并申请租约（同步等待回调结果，带超时兜底）。
    bool Start(const Options& opts, std::string& err);
    /// 注册/更新一个实例（写主键 + 组键，均挂同一 lease）。
    bool Register(const ServiceInstance& inst, std::string& err);
    /// 更新负载字段（load/capacity），复用已注册实例的其他字段。
    bool UpdateLoad(int load, int capacity, std::string& err);
    /// 撤销租约，键由 lease 到期自动删除。
    void Stop();

    bool        Started() const { return started_; }
    int64_t     LeaseId() const { return lease_id_; }
    const ServiceInstance& Local() const { return local_; }

private:
    bool WriteKeys(std::string& err);

    bool        started_{false};
    int64_t     lease_id_{0};
    std::string etcd_url_;
    std::string cluster_;
    ServiceInstance local_;
    std::shared_ptr<void> keepalive_;
};

} // namespace gb
} // export
