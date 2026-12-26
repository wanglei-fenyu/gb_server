#include "misc/runtime_config.h"
#include "misc/nats_subject.h"

#include <yaml-cpp/yaml.h>

#include <sstream>

namespace gb::config
{

namespace
{

template <typename T>
T Scalar(const YAML::Node& parent, const char* key, T fallback)
{
    YAML::Node v = parent[key];
    if (!v || !v.IsScalar())
        return fallback;
    try
    {
        return v.as<T>();
    }
    catch (const YAML::Exception&)
    {
        return fallback;
    }
}

bool IntSeq(const YAML::Node& parent, const char* key, std::vector<int>& out)
{
    out.clear();
    YAML::Node v = parent[key];
    if (!v || !v.IsSequence())
        return false;
    for (const auto& item : v)
    {
        try
        {
            out.push_back(item.as<int>());
        }
        catch (const YAML::Exception&)
        {
            return false;
        }
    }
    return true;
}

std::string At(const std::string& path)
{
    return "config.yml: " + path;
}

} // namespace

std::set<int> RuntimeConfig::RegisteredSegments() const
{
    std::set<int> out;
    for (const auto& [seg, rule] : routes)
        out.insert(seg);
    return out;
}

int RuntimeConfig::GroupOf(const std::string& service, int instance) const
{
    // 只有 game / gateway 参与分组；与 Go config.groupOf 语义一致。
    // 旧实现对其他服务误用 gateway 列表，会把 db 等进程写进组键。
    if (service != "game" && service != "gateway")
        return -1;
    for (const auto& [id, g] : groups)
    {
        const auto& list = (service == "game") ? g.game : g.gateway;
        for (int i : list)
            if (i == instance)
                return id;
    }
    return -1;
}

std::string RuntimeConfig::GameSubject(int group, int instance)
{
    return nats::InstancePrefix("game", group, instance);
}

int RuntimeConfig::WorkerCountOf(const std::string& service) const
{
    const auto it = workers.find(service);
    if (it == workers.end() || it->second < 1)
        return 1;
    return it->second;
}

bool LoadRuntimeConfig(const std::string& yml_path, RuntimeConfig& out, std::string& err)
{
    out = RuntimeConfig{};

    YAML::Node root;
    try
    {
        root = YAML::LoadFile(yml_path);
    }
    catch (const YAML::Exception& e)
    {
        err = "config.yml 解析失败 (" + yml_path + "): " + e.what();
        return false;
    }
    if (!root || !root.IsMap())
    {
        err = "config.yml 根节点必须是映射: " + yml_path;
        return false;
    }

    out.message_stride = Scalar<int>(root, "message_stride", 10000);
    out.virtual_nodes  = Scalar<int>(root, "virtual_nodes", 64);
    if (out.message_stride < 2 || out.message_stride > 1000000)
    {
        err = At("message_stride") + " 非法: " + std::to_string(out.message_stride);
        return false;
    }

    // ---- message_routes ----
    if (YAML::Node routes = root["message_routes"]; routes && routes.IsMap())
    {
        for (auto it = routes.begin(); it != routes.end(); ++it)
        {
            int seg = -1;
            try { seg = it->first.as<int>(); }
            catch (const YAML::Exception&) { err = At("message_routes") + " 的段位键必须是整数"; return false; }
            const YAML::Node& n = it->second;
            RouteRule r;
            r.segment      = seg;
            r.app_type     = Scalar<int>(n, "app_type", 0);
            r.name         = Scalar<std::string>(n, "name", "");
            r.transport    = Scalar<std::string>(n, "transport", "tcp");
            r.subject      = Scalar<std::string>(n, "subject", "");
            r.group_scoped = Scalar<bool>(n, "group_scoped", false);
            if (r.name.empty() || r.app_type <= 0 || (r.transport != "tcp" && r.transport != "nats"))
            {
                err = At("message_routes." + std::to_string(seg)) + " 字段非法（需要 name/app_type/transport）";
                return false;
            }
            if (r.transport == "nats" && r.subject.empty())
            {
                err = At("message_routes." + std::to_string(seg)) + " 走 nats 必须配 subject";
                return false;
            }
            out.routes[seg] = std::move(r);
        }
    }

    // ---- groups ----
    if (YAML::Node groups = root["groups"]; groups && groups.IsMap())
    {
        for (auto it = groups.begin(); it != groups.end(); ++it)
        {
            int id = -1;
            try { id = it->first.as<int>(); }
            catch (const YAML::Exception&) { err = At("groups") + " 的组号必须是整数"; return false; }
            const YAML::Node& n = it->second;
            GroupDef g;
            g.id     = id;
            g.weight = Scalar<int>(n, "weight", 1);
            if (g.weight < 1)
            {
                err = At("groups." + std::to_string(id) + ".weight") + " 必须 >= 1";
                return false;
            }
            if (!IntSeq(n, "game", g.game) || !IntSeq(n, "gateway", g.gateway))
            {
                err = At("groups." + std::to_string(id)) + " 需要 game / gateway 实例号序列";
                return false;
            }
            if (g.game.empty() || g.gateway.empty())
            {
                err = At("groups." + std::to_string(id)) + " 组内 game 与 gateway 都不能为空";
                return false;
            }
            out.groups[id] = std::move(g);
        }
    }
    if (out.groups.empty())
    {
        err = At("groups") + " 至少配置一个组";
        return false;
    }

    // ---- blacklist ----
    if (YAML::Node bl = root["blacklist"]; bl && bl.IsMap())
    {
        if (YAML::Node t = bl["types"]; t && t.IsSequence())
        {
            for (const auto& v : t)
            {
                try { out.blacklist.types.insert(v.as<uint32_t>()); }
                catch (const YAML::Exception&) { err = At("blacklist.types") + " 含非整数值"; return false; }
            }
        }
        if (YAML::Node s = bl["segments"]; s && s.IsSequence())
        {
            for (const auto& v : s)
            {
                try { out.blacklist.segments.insert(v.as<int>()); }
                catch (const YAML::Exception&) { err = At("blacklist.segments") + " 含非整数值"; return false; }
            }
        }
    }

    // ---- heartbeat ----
    if (YAML::Node hb = root["heartbeat"]; hb && hb.IsMap())
    {
        if (YAML::Node c = hb["client"]; c && c.IsMap())
        {
            out.heartbeat.client_interval_sec = Scalar<int>(c, "interval_sec", 10);
            out.heartbeat.miss               = Scalar<int>(c, "miss", 3);
            out.heartbeat.idle_timeout_sec   = Scalar<int>(c, "idle_timeout_sec", 45);
        }
        if (YAML::Node i = hb["internal"]; i && i.IsMap())
        {
            out.heartbeat.ka_idle_sec     = Scalar<int>(i, "tcp_keepalive_idle_sec", 30);
            out.heartbeat.ka_interval_sec = Scalar<int>(i, "tcp_keepalive_interval_sec", 10);
            out.heartbeat.ka_count        = Scalar<int>(i, "tcp_keepalive_count", 3);
        }
        if (out.heartbeat.client_interval_sec < 1 || out.heartbeat.miss < 1 ||
            out.heartbeat.idle_timeout_sec < out.heartbeat.client_interval_sec)
        {
            err = At("heartbeat.client") + " 参数非法";
            return false;
        }
    }

    // ---- player_route ----
    if (YAML::Node pr = root["player_route"]; pr && pr.IsMap())
    {
        out.player_route.key_prefix               = Scalar<std::string>(pr, "key_prefix", "player_route:");
        out.player_route.ttl_sec                  = Scalar<int>(pr, "ttl_sec", 86400);
        out.player_route.pick_strategy            = Scalar<std::string>(pr, "pick_strategy", "consistent_hash");
        out.player_route.load_report_interval_sec = Scalar<int>(pr, "load_report_interval_sec", 5);
        out.player_route.capacity_per_game        = Scalar<int>(pr, "capacity_per_game", 1000);
        if (out.player_route.key_prefix.empty() || out.player_route.ttl_sec < 1 ||
            out.player_route.pick_strategy != "consistent_hash" ||
            out.player_route.capacity_per_game < 1)
        {
            err = At("player_route") + " 参数非法";
            return false;
        }
    }

    // ---- worker（按服务配置 Normal Worker 数量，1..64；缺省 1）----
    if (YAML::Node wk = root["worker"]; wk && wk.IsMap())
    {
        for (auto it = wk.begin(); it != wk.end(); ++it)
        {
            std::string name;
            try { name = it->first.as<std::string>(); }
            catch (const YAML::Exception&)
            {
                err = At("worker") + " 的服务名必须是字符串";
                return false;
            }
            if (name.empty())
            {
                err = At("worker") + " 含空服务名";
                return false;
            }
            int count = 0;
            try { count = it->second.as<int>(); }
            catch (const YAML::Exception&)
            {
                err = At("worker." + name) + " 必须是整数";
                return false;
            }
            if (count < 1 || count > 64)
            {
                err = At("worker." + name) + " 数量非法: " + std::to_string(count) + "（应为 1..64）";
                return false;
            }
            out.workers[name] = count;
        }
    }
    return true;
}

} // namespace gb::config
