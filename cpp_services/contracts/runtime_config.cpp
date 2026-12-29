module;
#include <yaml-cpp/yaml.h>
#include <sstream>

#include <string>
#include <set>
#include <cstdint>
#include <asio.hpp>
#include <asio/error.hpp>
#include <map>
#include <utility>
#include <vector>
module gb.contracts;
import gb.base.config;
import gb.base.misc;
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

std::string At(const std::string& path)
{
    return "config.yml: " + path;
}

} // namespace

int RuntimeConfig::AppTypeOf(const std::string& service) const
{
    const auto it = app_type_by_name.find(service);
    return it == app_type_by_name.end() ? 0 : it->second;
}

std::set<std::string> RuntimeConfig::ServiceNames() const
{
    std::set<std::string> out;
    for (const auto& [name, type] : app_type_by_name)
        out.insert(name);
    return out;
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

int RuntimeConfig::ThreadPoolSizeOf(const std::string& service) const
{
    const auto it = thread_pool_sizes.find(service);
    if (it == thread_pool_sizes.end() || it->second < 1)
        return 0;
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

    out.virtual_nodes = Scalar<int>(root, "virtual_nodes", 64);

    // ---- service_types：name → app_type 反查表 ----
    // 清单里的 app 是服务名，网关转发时需要换成 APP_TYPE 数字；映射只在这里维护一份。
    if (YAML::Node types = root["service_types"]; types && types.IsMap())
    {
        for (auto it = types.begin(); it != types.end(); ++it)
        {
            int app_type = 0;
            try { app_type = it->first.as<int>(); }
            catch (const YAML::Exception&) { continue; }
            const std::string name = Scalar<std::string>(it->second, "name", "");
            if (app_type > 0 && !name.empty())
                out.app_type_by_name[name] = app_type;
        }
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
        out.player_route.ttl_sec                  = Scalar<int>(pr, "ttl_sec", 604800);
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

    // ---- thread_pool（按服务配置抢占式线程池，0 = 不启动；1..64 = 线程数）----
    // 键必须是 service_types 登记过的服务名：只给需要的服务写条目，写错直接启动失败，
    // 避免「以为给 scene 配了，实际拼错服务名却静默不启动」。
    if (YAML::Node tp = root["thread_pool"]; tp && tp.IsMap())
    {
        for (auto it = tp.begin(); it != tp.end(); ++it)
        {
            std::string name;
            try { name = it->first.as<std::string>(); }
            catch (const YAML::Exception&)
            {
                err = At("thread_pool") + " 的服务名必须是字符串";
                return false;
            }
            if (out.app_type_by_name.count(name) == 0)
            {
                err = At("thread_pool." + name) + " 服务名未在 service_types 登记";
                return false;
            }
            int count = 0;
            try { count = it->second.as<int>(); }
            catch (const YAML::Exception&)
            {
                err = At("thread_pool." + name) + " 必须是整数";
                return false;
            }
            if (count < 0 || count > 64)
            {
                err = At("thread_pool." + name) + " 数量非法: " + std::to_string(count) +
                      "（应为 0..64，0 = 不启动）";
                return false;
            }
            out.thread_pool_sizes[name] = count;
        }
    }
    return true;
}

} // namespace gb::config
