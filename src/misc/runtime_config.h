#pragma once
// ============================================================================
// src/misc/runtime_config.h — 新增配置段的结构化读取（C++ 侧）
//
// 只解析 config.yml 里的纯结构段（groups / message_routes / blacklist /
// heartbeat / player_route），不做 ${KEY} 展开：这些段不含敏感信息，
// 展开工作由 ConfigLoader 负责其余部分。
// 职责单一：文件 → 结构体 + 校验；不连网络、不碰 etcd / NATS。
// ============================================================================
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace gb::config
{

struct RouteRule
{
    int         segment{0};
    int         app_type{0};
    std::string name;
    std::string transport;  ///< tcp / nats
    std::string subject;    ///< transport=nats 时有效
    bool        group_scoped{false};
};

struct GroupDef
{
    int              id{0};
    int              weight{1};
    std::vector<int> game;     ///< 组内 game 实例号
    std::vector<int> gateway;  ///< 组内 gateway 实例号
};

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
    std::string key_prefix{"player_route:"};
    int         ttl_sec{86400};
    std::string pick_strategy{"consistent_hash"};
    int         load_report_interval_sec{5};
    int         capacity_per_game{1000};
};

struct RuntimeConfig
{
    int                   message_stride{10000};
    int                   virtual_nodes{64};
    std::map<int, RouteRule> routes;
    std::map<int, GroupDef>  groups;
    BlacklistDef          blacklist;
    HeartbeatDef          heartbeat;
    PlayerRouteDef        player_route;
    /// 每类服务的 Normal Worker 数量（config.yml 的 worker: 段，键为服务名，缺省 1）。
    std::map<std::string, int> workers;

    /// 已登记的跨进程段位集合（供 MessageCatalog::ValidateSegments 使用）。
    std::set<int> RegisteredSegments() const;
    /// 当前实例所属组（找不到返回 -1）。
    int GroupOf(const std::string& service, int instance) const;
    /// 某类服务配置的 Worker 数；未配置返回 1。
    int WorkerCountOf(const std::string& service) const;
    /// 构造某组某实例 game 的专属 NATS 通道前缀。
    static std::string GameSubject(int group, int instance);
};

/// 从 config.yml 加载上述结构段并校验；失败返回 false，err 含具体路径与原因。
bool LoadRuntimeConfig(const std::string& yml_path, RuntimeConfig& out, std::string& err);

} // namespace gb::config
