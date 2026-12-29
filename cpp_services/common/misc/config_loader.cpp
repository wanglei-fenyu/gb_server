module;
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>
#include <yaml-cpp/yaml.h>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>

#include <utility>
#include <cstddef>
#include <asio.hpp>
#include <asio/error.hpp>
module gb.base.config;
import gb.base.misc;

namespace gb::config
{

namespace
{

constexpr int kMaxExpandDepth = 8;

const char* ToString(EndpointKind kind)
{
    switch (kind)
    {
        case EndpointKind::Tcp:    return "tcp";
        case EndpointKind::Http:   return "http";
        case EndpointKind::Admin:  return "admin";
        case EndpointKind::GoHttp: return "go_http";
        case EndpointKind::Kcp:    return "kcp";
    }
    return "unknown";
}

bool KindFromName(const std::string& name, EndpointKind& out)
{
    if (name == "tcp")            { out = EndpointKind::Tcp;    return true; }
    if (name == "http")           { out = EndpointKind::Http;   return true; }
    if (name == "admin")          { out = EndpointKind::Admin;  return true; }
    if (name == "go_http")        { out = EndpointKind::GoHttp; return true; }
    if (name == "kcp")            { out = EndpointKind::Kcp;    return true; }
    return false;
}

/// 取值优先级：进程环境变量 > .env。进程 env 存在即覆盖（含空值，由后续字段校验判空）。
bool Lookup(const EnvMap& env_file, const std::string& key, std::string& out)
{
    const char* v = std::getenv(key.c_str());
    if (v)
    {
        out = v;
        return true;
    }
    const auto it = env_file.find(key);
    if (it == env_file.end())
        return false;
    out = it->second; // .env 兜底；即使为空也算"已定义"
    return true;
}

bool StartsWith(const std::string& s, const std::string& prefix)
{
    return s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0;
}

/// 展开 ${KEY}，可递归（值里仍含 ${} 时继续），带深度与自引用保护。
bool ExpandValue(const std::string& raw, const std::string& path,
                 const EnvMap& env_file, std::string& out, std::string& err)
{
    std::string cur = raw;
    for (int depth = 0; depth < kMaxExpandDepth; ++depth)
    {
        bool replaced = false;
        std::string next;
        std::size_t pos = 0;
        while (pos < cur.size())
        {
            const std::size_t begin = cur.find("${", pos);
            if (begin == std::string::npos)
            {
                next += cur.substr(pos);
                break;
            }
            next += cur.substr(pos, begin - pos);
            const std::size_t end = cur.find('}', begin + 2);
            if (end == std::string::npos)
            {
                err = "config.yml: " + path + " 的 ${ 未闭合";
                return false;
            }
            const std::string key = cur.substr(begin + 2, end - begin - 2);
            std::string       value;
            if (!Lookup(env_file, key, value))
            {
                if (StartsWith(key, "GB_MONGO_"))
                {
                    // MongoDB 为可选中间件：.env / 进程 env 未定义 GB_MONGO_* 时按空串处理
                    // （host 为空 = 不启用），由 LoadMongoConfig 校验其余字段
                    value.clear();
                }
                else
                {
                    err = "config.yml: " + path + " 引用了未定义的键 ${" + key +
                          "}（请在 .env 中定义，或注入同名进程环境变量；进程 env 优先）";
                    return false;
                }
            }
            next += value;
            replaced = true;
            pos = end + 1;
        }
        if (!replaced)
        {
            out = cur;
            return true;
        }
        if (next == cur)
        {
            err = "config.yml: " + path + " 存在自引用循环: " + cur;
            return false;
        }
        cur = std::move(next);
    }
    err = "config.yml: " + path + " 的变量展开超过 " + std::to_string(kMaxExpandDepth) +
          " 层（疑似循环引用）: " + cur;
    return false;
}

void Flatten(const YAML::Node& node, const std::string& prefix,
             std::map<std::string, std::string>& out)
{
    if (node.IsScalar())
    {
        out[prefix] = node.as<std::string>();
        return;
    }
    if (node.IsMap())
    {
        for (auto it = node.begin(); it != node.end(); ++it)
        {
            const std::string key   = it->first.as<std::string>();
            const std::string child = prefix.empty() ? key : (prefix + "." + key);
            Flatten(it->second, child, out);
        }
    }
    else if (node.IsSequence())
    {
        std::size_t i = 0;
        for (auto it = node.begin(); it != node.end(); ++it)
            Flatten(*it, prefix + "." + std::to_string(i++), out);
    }
}

struct ServiceType
{
    int         app_type = 0;
    std::string name;
    std::string kind;
    bool        kinds[kEndpointKindCount] = {};
};

/// 连续 APP_TYPE 直接作为端口分块槽位：1..kMaxAppType（0=APP_None 非法）。
bool TypeSlot(int app_type, int& slot)
{
    if (app_type <= 0 || app_type > kMaxAppType)
        return false;
    slot = app_type;
    return true;
}

std::string Describe(const Endpoint& e)
{
    return e.service + "[" + std::to_string(e.instance_id) + "]." + ToString(e.kind) +
           " (app_type=" + std::to_string(e.app_type) + ", port=" +
           std::to_string(e.port) + ")";
}

} // namespace

const char* EndpointKindName(EndpointKind kind)
{
    return ToString(kind);
}

bool IsValidClusterName(std::string_view name, std::string& err)
{
    err.clear();
    if (name.empty())
    {
        err = "为空（应引用 .env 中的 GB_CLUSTER，如 win_dev / linux_dev）";
        return false;
    }
    if (name.size() > 31)
    {
        err = "过长: \"" + std::string(name) + "\"（最多 31 字符）";
        return false;
    }
    if (name[0] < 'a' || name[0] > 'z')
    {
        err = "非法: \"" + std::string(name) + "\"（首字符须为小写字母 a-z）";
        return false;
    }
    for (char c : name)
    {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
        if (!ok)
        {
            err = "非法: \"" + std::string(name) +
                  "\"（只允许小写字母、数字、下划线，且不能含 . * > 与空白）";
            return false;
        }
    }
    if (name == "broadcast" || name == "group" || name == "all")
    {
        err = "非法: \"" + std::string(name) + "\"（不得使用 NATS 保留词 broadcast/group/all）";
        return false;
    }
    return true;
}

std::string ClusterName()
{
    auto* loader = ConfigLoader::Instance();
    if (loader)
    {
        const std::string& c = loader->Cluster();
        if (!c.empty())
            return c;
    }
    const char* env = std::getenv("GB_CLUSTER");
    if (env && *env)
        return env;
    return "default";
}

std::string ClusterSubject(const std::string& subject)
{
    if (subject.empty() || subject[0] == '_')
        return subject;
    return ClusterName() + "." + subject;
}

std::string ClusterQueue(const std::string& queue)
{
    if (queue.empty())
        return queue;
    return ClusterName() + "-" + queue;
}

std::string ClusterScoped(const std::string& suffix, char sep)
{
    return ClusterName() + sep + suffix;
}

void ConfigLoader::SetPaths(std::string yml_path, std::string env_path)
{
    Reset();
    yml_path_ = std::move(yml_path);
    env_path_ = std::move(env_path);
}

void ConfigLoader::SetInstanceId(int id)
{
    instance_id_     = id;
    instance_id_set_ = true;
}

void ConfigLoader::Reset()
{
    env_file_.clear();
    flat_.clear();
    cluster_.clear();
    endpoints_.clear();
    bind_ip_.clear();
    advertise_ip_.clear();
    loaded_ = false;
}

bool ConfigLoader::LookupEnv(const std::string& key, std::string& out) const
{
    return Lookup(env_file_, key, out);
}

bool ConfigLoader::Has(const std::string& path) const
{
    return flat_.find(path) != flat_.end();
}

bool ConfigLoader::GetString(const std::string& path, std::string& out,
                             std::string& err, bool required) const
{
    err.clear();
    const auto it = flat_.find(path);
    if (it == flat_.end())
    {
        if (!required)
            return true;
        err = "config.yml 缺少配置项: " + path;
        return false;
    }
    out = it->second;
    return true;
}

bool ConfigLoader::GetInt(const std::string& path, int& out, int lo, int hi,
                          std::string& err, bool required) const
{
    std::string raw;
    if (!GetString(path, raw, err, required))
        return false;
    if (raw.empty())
        return true;
    int v = 0;
    if (!strutil::parse_int(raw, v) || v < lo || v > hi)
    {
        err = "config.yml: " + path + " 非法: \"" + raw + "\"（应为 " +
              std::to_string(lo) + ".." + std::to_string(hi) + " 的整数）";
        return false;
    }
    out = v;
    return true;
}

bool ConfigLoader::GetBool(const std::string& path, bool& out,
                           std::string& err, bool required) const
{
    std::string raw;
    if (!GetString(path, raw, err, required))
        return false;
    if (raw.empty())
        return true;
    const std::string v = std::string(strutil::trim_view(raw));
    if (v == "true" || v == "1" || v == "yes")       { out = true;  return true; }
    if (v == "false" || v == "0" || v == "no")       { out = false; return true; }
    err = "config.yml: " + path + " 非法: \"" + raw + "\"（应为 true/false）";
    return false;
}

bool ConfigLoader::GetPort(const std::string& path, uint16_t& out,
                           std::string& err, bool required) const
{
    std::string raw;
    if (!GetString(path, raw, err, required))
        return false;
    if (raw.empty())
        return true;
    if (!strutil::parse_port(raw, out))
    {
        err = "config.yml: " + path + " 非法: \"" + raw + "\"（应为 1..65535）";
        return false;
    }
    return true;
}

bool ConfigLoader::Load(std::string& err)
{
    if (loaded_)
        return true;
    return LoadInternal(err);
}

bool ConfigLoader::LoadInternal(std::string& err)
{
    // ---- 1. 路径解析 ----
    if (yml_path_.empty())
        yml_path_ = ResPath::Instance()->FindResPath("config/config.yml");
    if (env_path_.empty())
    {
        // GB_ENV_FILE 是元配置，只从进程环境读取（部署生成器用它在实例目录里指定专属 .env）
        const char* custom = std::getenv("GB_ENV_FILE");
        env_path_ = (custom && *custom) ? std::string(custom)
                                        : ResPath::Instance()->FindResPath("config/.env");
    }

    // ---- 2. .env（可选；缺失不直接失败，由 ${KEY} 的 fail-fast 精确报出缺哪个键）----
    std::error_code ec;
    if (std::filesystem::exists(env_path_, ec) && !ec)
    {
        EnvMap      parsed;
        std::string env_err;
        if (!ReadEnvFile(env_path_, parsed, env_err))
        {
            err = ".env 解析失败: " + env_err;
            return false;
        }
        env_file_ = std::move(parsed);
    }

    // ---- 3. 实例号：CLI 显式设置 > 进程 env/.env 的 GB_INSTANCE_ID > 0 ----
    if (!instance_id_set_)
    {
        std::string raw;
        if (LookupEnv("GB_INSTANCE_ID", raw) && !std::string(strutil::trim_view(raw)).empty())
        {
            int id = 0;
            if (!strutil::parse_int(raw, id) || id < 1 || id > kMaxInstanceId)
            {
                err = "GB_INSTANCE_ID 非法: \"" + raw + "\"（应为 1.." +
                      std::to_string(kMaxInstanceId) + "）";
                return false;
            }
            instance_id_ = id;
        }
    }

    // ---- 4. YAML + ${KEY} 展开 ----
    YAML::Node root;
    try
    {
        root = YAML::LoadFile(yml_path_);
    }
    catch (const YAML::Exception& e)
    {
        err = "加载配置失败: " + yml_path_ + " (" + e.what() + ")";
        return false;
    }
    if (!root || !root.IsMap())
    {
        err = "配置文件缺少映射根节点: " + yml_path_;
        return false;
    }

    std::map<std::string, std::string> raw_flat;
    Flatten(root, "", raw_flat);
    flat_.clear();
    for (const auto& [path, raw] : raw_flat)
    {
        std::string value;
        if (!ExpandValue(raw, path, env_file_, value, err))
        {
            flat_.clear();
            return false;
        }
        flat_[path] = std::move(value);
    }

    // ---- 4b. 集群标识：必填，统一驱动 NATS / etcd / Redis / Mongo / PG 的集群隔离 ----
    {
        std::string raw_cluster;
        if (!GetString("cluster", raw_cluster, err))
        {
            flat_.clear();
            return false;
        }
        std::string cluster_err;
        if (!IsValidClusterName(raw_cluster, cluster_err))
        {
            err = "config.yml: cluster " + cluster_err;
            flat_.clear();
            return false;
        }
        cluster_ = raw_cluster;
    }

    // ---- 5. 端口表与校验 ----
    if (!BuildEndpoints(err))
    {
        flat_.clear();
        cluster_.clear();
        endpoints_.clear();
        return false;
    }

    loaded_ = true;
    return true;
}

bool ConfigLoader::BuildEndpoints(std::string& err)
{
    endpoints_.clear();

    // ---- 1. 端口分块参数：按类别基准 + 类型块偏移 + (实例号 - 1) ----
    int stride = 0;
    if (!GetInt("port_stride", stride, 1, 1000, err))
        return false;

    int bases[kEndpointKindCount];
    for (int& b : bases) b = -1;
    for (const auto& [path, value] : flat_)
    {
        if (!StartsWith(path, "port_bases."))
            continue;
        const std::string field = path.substr(sizeof("port_bases.") - 1);
        EndpointKind      kind{};
        if (!KindFromName(field, kind))
        {
            err = "config.yml: 未知的 port_bases 端点类别 \"" + field + "\"";
            return false;
        }
        int base = 0;
        if (!strutil::parse_int(value, base) || base < 1 || base > 65535)
        {
            err = "config.yml: " + path + " 非法: \"" + value + "\"（基准端口应为 1..65535）";
            return false;
        }
        bases[static_cast<int>(kind)] = base;
    }
    bool any_base = false;
    for (int b : bases) any_base = any_base || b >= 0;
    if (!any_base)
    {
        err = "config.yml 缺少 port_bases 端口基准表";
        return false;
    }

    // ---- 2. 服务类型表：name / kind / kinds[] ----
    std::map<int, ServiceType> types;
    for (const auto& [path, value] : flat_)
    {
        if (!StartsWith(path, "service_types."))
            continue;
        const std::size_t dot = path.find('.', sizeof("service_types.") - 1);
        if (dot == std::string::npos)
            continue;
        const std::string type_str = path.substr(sizeof("service_types.") - 1,
                                                 dot - (sizeof("service_types.") - 1));
        const std::string field    = path.substr(dot + 1);
        int               app_type = 0;
        int               slot     = 0;
        if (!strutil::parse_int(type_str, app_type) || !TypeSlot(app_type, slot))
        {
            err = "config.yml: service_types 的键必须是 APP_TYPE 数值（1.." +
                  std::to_string(kMaxAppType) + "），实际 \"" + type_str + "\"";
            return false;
        }
        ServiceType& st = types[app_type];
        st.app_type     = app_type;
        if (field == "name")
            st.name = value;
        else if (field == "kind")
            st.kind = value;
        else if (StartsWith(field, "kinds."))
        {
            EndpointKind kind{};
            if (!KindFromName(value, kind))
            {
                err = "config.yml: " + path + " 非法端点类别 \"" + value + "\"";
                return false;
            }
            st.kinds[static_cast<int>(kind)] = true;
        }
        else
        {
            EndpointKind legacy{};
            if (KindFromName(field, legacy))
            {
                err = "config.yml: " + path +
                      " 旧式服务级基准端口已废弃，请改用 port_bases + service_types.<type>.kinds";
                return false;
            }
        }
    }
    if (types.empty())
    {
        err = "config.yml 缺少 service_types 端口表";
        return false;
    }

    std::string bind_ip;
    if (!GetString("bind_ip", bind_ip, err))
        return false;
    if (std::string(strutil::trim_view(bind_ip)).empty())
    {
        err = "config.yml: bind_ip 为空（应引用 .env 中的 GB_BIND_IP）";
        return false;
    }

    // ---- 2b. 对外宣告地址（advertise_ip）与监听地址（bind_ip）分离 ----
    // bind_ip 允许通配（0.0.0.0 / ::），只用于 socket 监听；
    // 其他进程连接、etcd 注册、下发给客户端的 gate 地址必须用具体可达 IP，
    // 否则会出现「连 0.0.0.0:port 失败」这类运行期专线故障。
    std::string advertise_ip;
    if (!GetString("advertise_ip", advertise_ip, err, false))
        return false;
    if (std::string(strutil::trim_view(advertise_ip)).empty())
        advertise_ip = bind_ip;
    if (advertise_ip == "0.0.0.0" || advertise_ip == "::" || advertise_ip == "[::]" ||
        advertise_ip == "::0")
    {
        err = "config.yml: advertise_ip 不能是通配地址 \"" + advertise_ip +
              "\"（应在 .env 中把 GB_ADVERTISE_IP 填为真实可达 IP；bind_ip 可继续用 0.0.0.0）";
        return false;
    }
    bind_ip_      = bind_ip;
    advertise_ip_ = advertise_ip;

    // ---- 3. instances.<service>.<index> = instance_id（1..kMaxInstanceId）----
    std::map<std::string, std::vector<int>> instances;
    for (const auto& [path, value] : flat_)
    {
        if (!StartsWith(path, "instances."))
            continue;
        const std::string rest = path.substr(sizeof("instances.") - 1);
        const std::size_t dot  = rest.find('.');
        const std::string name = (dot == std::string::npos) ? rest : rest.substr(0, dot);
        int               id   = 0;
        if (!strutil::parse_int(value, id) || id < 1 || id > kMaxInstanceId)
        {
            err = "config.yml: " + path + " 非法: \"" + value + "\"（实例号应为 1.." +
                  std::to_string(kMaxInstanceId) + "）";
            return false;
        }
        instances[name].push_back(id);
    }

    std::map<std::string, int> name_to_type;
    for (const auto& [app_type, st] : types)
        if (!st.name.empty())
            name_to_type[st.name] = app_type;

    // ---- 4. 按 (服务类型块, 实例号) 计算端口并校验全局唯一 ----
    std::map<uint16_t, Endpoint> used;
    for (const auto& [name, ids] : instances)
    {
        const auto it = name_to_type.find(name);
        if (it == name_to_type.end())
        {
            err = "config.yml: instances." + name + " 未在 service_types 中登记（未知的 app_type）";
            return false;
        }
        const ServiceType& st = types.at(it->second);
        int               slot = 0;
        TypeSlot(st.app_type, slot);
        for (int id : ids)
        {
            for (int k = 0; k < kEndpointKindCount; ++k)
            {
                if (!st.kinds[k])
                    continue;
                if (bases[k] < 0)
                {
                    err = "config.yml: " + name + " 声明了 " +
                          ToString(static_cast<EndpointKind>(k)) +
                          " 端点，但 port_bases 未配置该类别基准端口";
                    return false;
                }
                const int port = bases[k] + slot * stride + (id - 1);
                if (port < 1 || port > 65535)
                {
                    err = "config.yml: " + name + "[" + std::to_string(id) + "]." +
                          ToString(static_cast<EndpointKind>(k)) + " 端口越界: " +
                          std::to_string(port);
                    return false;
                }
                Endpoint e;
                e.app_type    = st.app_type;
                e.service     = name;
                e.kind        = static_cast<EndpointKind>(k);
                e.instance_id = id;
                e.ip          = advertise_ip_;
                e.port        = static_cast<uint16_t>(port);
                const auto prev = used.find(e.port);
                if (prev != used.end())
                {
                    err = "config.yml: 端口冲突 " + std::to_string(e.port) + " — " +
                          Describe(prev->second) + " 与 " + Describe(e) +
                          "（请调整 port_bases / port_stride / instances）";
                    return false;
                }
                used[e.port] = e;
                endpoints_.push_back(e);
            }
        }
    }
    return true;
}

bool ConfigLoader::HasEndpointKind(int app_type, EndpointKind kind)
{
    if (!loaded_)
    {
        std::string err;
        if (!Load(err))
            return false;
    }
    for (const auto& e : endpoints_)
    {
        if (e.app_type == app_type && e.kind == kind)
            return true;
    }
    return false;
}

bool ConfigLoader::GetEndpoint(int app_type, EndpointKind kind, int instance_id,
                               std::string& ip, uint16_t& port, std::string& err)
{
    if (!loaded_)
    {
        if (!Load(err))
            return false;
    }
    for (const auto& e : endpoints_)
    {
        if (e.app_type == app_type && e.kind == kind && e.instance_id == instance_id)
        {
            ip   = e.ip;
            port = e.port;
            return true;
        }
    }
    err = "config.yml 未找到端点: app_type=" + std::to_string(app_type) +
          ", kind=" + ToString(kind) + ", instance_id=" + std::to_string(instance_id) +
          "（检查 service_types 与 instances）";
    return false;
}

} // namespace gb::config
