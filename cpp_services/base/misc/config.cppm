// ============================================================================
// gb.base.config — 由 gb_base 原头文件合并而来（S4 模块化）
// 源：misc/config_value.h, misc/config_loader.h
// ============================================================================
module;
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

export module gb.base.config;
export import gb.base.misc;
export {
// 配置值解析：支持从环境变量或密钥文件注入敏感配置，避免口令/token 明文入库。
//
// 支持的写法：
//   env:NAME        → 读取环境变量 NAME（非空）
//   file:PATH       → 读取文件内容（去掉末尾 CR/LF，非空）
//   其他            → 字面量（去掉首尾空白）
//
// 例如 server_config.xml：
//   <password>env:GB_PG_PASSWORD</password>
//   <password>file:/run/secrets/pg_password</password>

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

// ============================================================================
// common/misc/config_loader.h — 统一配置加载器
//
// 配置体系（C++ 与 Go 服务语义一致）：
//   resource/config/.env        敏感信息：口令 / IP / 密钥 / URL，仅此一份，不入库
//   resource/config/config.yml  结构配置：值用 ${KEY} 引用 .env 中的键
//
// 规则：
//   1. 进程环境变量优先于 .env（容器/CI 注入同名变量即可覆盖文件中的值），.env 兜底
//   2. ${KEY} 递归展开；缺 key 立即 fail-fast，错误信息带 yml 路径 + key 名
//   3. file:PATH 仍可作为 Docker secrets 通道（见 config_value.h）
//   4. 端口 = port_bases[kind] + app_type * port_stride + (instance_id - 1)
//      app_type 为连续 APP_TYPE 枚举值（1..kMaxAppType，0=APP_None 不占端口块）
//      每一类服务的实例号都从 1 开始（kMaxInstanceId=100），按类型自动分块、互不冲突
//      展开后仍校验端口全局唯一、app_type 必须是已知键
//   5. 单例缓存，进程内只解析一次；Reset() 供测试重载
// ============================================================================


namespace gb::config
{

/// 端点类别（取代旧 UIR_TYPE 的 win/linux × tcp/http 组合）。
enum class EndpointKind
{
    Tcp,
    Http,
    Admin,
    GoHttp,
    Kcp, ///< 可靠 UDP 端点（scene 的客户端直连入口）
};

/// 端点类别总数；新增类别时同步改这里与 config.yml 的 port_bases。
constexpr int kEndpointKindCount = 5;

const char* EndpointKindName(EndpointKind kind);

/// 类型号上限：连续 APP_TYPE 枚举，1..64 对应 64 个端口块。
constexpr int kMaxAppType = 64;

/// 实例号上限：端口块 stride=100，实例号 1..100 对应偏移 0..99。
constexpr int kMaxInstanceId = 100;

struct Endpoint
{
    int          app_type    = 0;
    std::string  service;
    EndpointKind kind        = EndpointKind::Tcp;
    int          instance_id = 0;
    std::string  ip;
    uint16_t     port        = 0;
};

class ConfigLoader : public Singleton<ConfigLoader>
{
public:
    ConfigLoader() = default;

    /// 显式指定 yml / .env 路径（必须在 Load 之前调用；测试与部署生成器使用）。
    void SetPaths(std::string yml_path, std::string env_path);
    /// 当前进程实例号（默认 1；-i/--instance 或 .env 的 GB_INSTANCE_ID）。
    void SetInstanceId(int id);
    int  InstanceId() const { return instance_id_; }

    /// 幂等加载：读 .env → 读 config.yml → 展开 ${KEY} → 构建端口表 → 校验。
    /// 失败返回 false，err 含具体原因（yml 路径 + 键名 / 冲突的两组端点）。
    bool Load(std::string& err);
    bool IsLoaded() const { return loaded_; }
    /// 清空缓存（测试用；下一次 Load 重新解析）。
    void Reset();

    /// 进程 env 优先、.env 兜底的键值查询。可在 Load 之前调用。
    bool LookupEnv(const std::string& key, std::string& out) const;

    // ---- 扁平化配置读取，path 形如 "pgsql.host" ----
    bool Has(const std::string& path) const;
    bool GetString(const std::string& path, std::string& out, std::string& err,
                   bool required = true) const;
    bool GetInt(const std::string& path, int& out, int lo, int hi,
                std::string& err, bool required = true) const;
    bool GetBool(const std::string& path, bool& out, std::string& err,
                 bool required = true) const;
    bool GetPort(const std::string& path, uint16_t& out, std::string& err,
                 bool required = true) const;

    /// 按 (app_type, kind, instance_id) 取端点 ip + 端口。
    /// ip 为「对外宣告地址」advertise_ip（供其他进程连接、etcd 注册、下发给客户端），
    /// 不是监听地址；监听一律用 BindIp()。
    bool GetEndpoint(int app_type, EndpointKind kind, int instance_id,
                     std::string& ip, uint16_t& port, std::string& err);

    /// 该服务类型是否在 service_types.kinds 中声明了某类端点（不产生错误日志）。
    /// 可选端点探测（如给 etcd 注册填 http_addr）先用它判断，未声明直接跳过。
    bool HasEndpointKind(int app_type, EndpointKind kind);

    /// 监听地址（bind_ip，可为 0.0.0.0 / :: 通配）。
    const std::string& BindIp() const { return bind_ip_; }
    /// 对外宣告地址（advertise_ip；未配置时回退为 bind_ip，但不允许是通配地址）。
    const std::string& AdvertiseIp() const { return advertise_ip_; }

    const std::vector<Endpoint>& Endpoints() const { return endpoints_; }
    const std::string&           YmlPath() const { return yml_path_; }
    const std::string&           EnvPath() const { return env_path_; }
    const EnvMap&                EnvValues() const { return env_file_; }
    /// 当前集群标识（Load 成功后非空）。
    const std::string&           Cluster() const { return cluster_; }

private:
    bool LoadInternal(std::string& err);
    bool BuildEndpoints(std::string& err);

    std::string          yml_path_;
    std::string          env_path_;
    EnvMap               env_file_;
    std::string          cluster_; ///< 集群标识（config.yml 的 cluster）
    std::map<std::string, std::string> flat_; ///< 展开后的扁平配置
    std::vector<Endpoint> endpoints_;
    std::string          bind_ip_;      ///< 监听地址
    std::string          advertise_ip_; ///< 对外宣告地址（端点表 ip）
    int                  instance_id_     = 1;
    bool                 instance_id_set_ = false;
    bool                 loaded_          = false;
};

} // namespace gb::config
} // export
