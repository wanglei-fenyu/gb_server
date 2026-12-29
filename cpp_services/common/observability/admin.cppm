// ============================================================================
// gb.runtime.admin — 头文件合并模块（S7）
// 源：common/observability/admin_config.h, common/observability/admin_server.h
// ============================================================================
module;
#include <cstdint>
#include <string>
#include <atomic>
#include <functional>
#include <memory>
#include <string_view>
#include <utility>

export module gb.runtime.admin;
export {
// 运维管理面（admin HTTP）配置加载与校验。
//
// config.yml 约定：
//   admin:
//     token: "${GB_ADMIN_TOKEN}"     # 值来自 .env；也支持 file:PATH 的 secrets 通道
//   port_stride: 100
//   port_bases: { admin: 30000 }
//   service_types:
//     4: { name: login, kinds: [tcp, admin] }
//   instances:
//     login: [1]    # 端口 = 30000 + 4*100 + (1 - 1) = 30400
//
// service_types.kinds 未声明 admin（或 port_bases 未配 admin）时功能关闭（enabled=false，不算错误）。

namespace gb::ops
{

struct AdminEndpointConfig
{
    bool        enabled = false;
    std::string ip;
    uint16_t    port  = 0;
    std::string token; ///< 已解析的明文 token（仅内存持有，日志中禁止输出）
};

/// 从统一 ConfigLoader 读取并校验 admin 配置；失败返回 false 并把原因写入 err
///（同时记录错误日志）。app_type 为 APP_TYPE 的数值（int），避免 observability
/// 层反向依赖 contracts/app_types.h。
bool LoadAdminConfig(int app_type,
                     AdminEndpointConfig& out,
                     std::string& err);

} // namespace gb::ops

// 进程内运维管理面（admin HTTP）：
//   GET  /healthz  /livez       存活探针（无需鉴权）
//   GET  /readyz                就绪探针：逐项执行已注册的 ReadyCheck（无需鉴权）
//   GET  /metrics               Prometheus 文本指标（需 Bearer token）
//   GET  /version               构建/版本信息（需 Bearer token）
//   POST /admin/log/level       运行时调整日志级别（需 Bearer token）
// 监听地址由配置 bind_ip（GB_BIND_IP）决定（默认 0.0.0.0）；审计与鉴权失败都会写日志。


namespace gb
{

/// 解析 POST /admin/log/level 的请求：优先 JSON body {"level":"debug"}，
/// 其次 query 参数 ?level=debug。失败返回 false 并写 err。
bool ParseLogLevelRequest(std::string_view body,
                          std::string_view query,
                          std::string& level,
                          std::string& err);

class AdminServer
{
public:
    /// 就绪检查回调：返回 {是否就绪, 说明}
    using ReadyCheck = std::function<std::pair<bool, std::string>()>;

    AdminServer();
    ~AdminServer();

    AdminServer(const AdminServer&)            = delete;
    AdminServer& operator=(const AdminServer&) = delete;

    /// 绑定并启动 admin HTTP 服务（独立 io_context + 线程）。
    /// cfg.port 为 0 时由系统分配端口，可通过 Port() 获取实际端口。
    bool Start(const ops::AdminEndpointConfig& cfg,
               std::string app_name,
               int app_type,
               std::string version,
               std::string build_time,
               std::string& err);

    /// 停止服务并等待线程退出（幂等）。
    void Stop();

    bool     IsRunning() const { return running_.load(); }
    uint16_t Port() const { return bound_port_.load(); }

    /// 注册 /readyz 检查项（建议在 Start 前调用；内部有互斥保护）。
    void AddReadyCheck(std::string name, ReadyCheck check);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::atomic<bool>     running_{false};
    std::atomic<uint16_t> bound_port_{0};
};

} // namespace gb
} // export
