// ============================================================================
// gb.server.db.app : application — DbWorkerLogic 与 DbServer
// ============================================================================
module;
#include <asio.hpp>
#include <asio/error.hpp>
#include <utility>
#include <cstdint>
#include <memory>
#include <string>

export module gb.server.db.app : application;
import gb.base.metrics;
import gb.base.security;
import gb.contracts;
import gb.middleware.etcd;
import gb.middleware.nats;
import gb.middleware.redis;
import gb.net.http;
import gb.net.io;
import gb.runtime.app;
import gb.runtime.worker;
import gb.server.db.core;
import gb.base.proto_fwd;
import :nats_handlers;
import :shard;
export {
// ============================================================================
// server/db/app/application/application.cppm — db 服务的逻辑 Worker（只做生命周期编排）
//
// 多逻辑 Worker：每个 shard 对应一个 Worker，持有自己那片的 RouteTable
// 与 DbNatsHandlers；共享的 AuthService/RouteStore/PlayerPicker 由 App 注入。
// ============================================================================


class DbWorkerLogic : public gb::IWorkerLogic
{
public:
    struct Deps
    {
        /// App 成员 shards_ 的地址：CreateWorkerLogic() 早于 OnServerInit()，
        /// 片状态在 OnStartup() 时才解析。
        const gb::ShardSet<gb::db::DbShard>* shards{nullptr};
        size_t                               shard_index{0};
        /// App 成员 service_directory_ 的地址；仅 shard 0 在 OnStartup 启动发现。
        const std::shared_ptr<gb::ServiceDirectory>* discovery{nullptr};
    };

    explicit DbWorkerLogic(Deps deps) : deps_(std::move(deps)) {}

    int OnStartup() override;
    int OnUpdate(float elapsed) override;
    int OnTick(float elapsed) override;
    int OnCleanup() override;

private:
    Deps                               deps_;
    std::shared_ptr<gb::db::DbShard>   shard_;
};

/// DB 服务器：对外提供 HTTP 注册/登录/会话校验接口。
///
/// 架构（见 server/db/CMakeLists.txt）：
///   db_server      → HTTP 注册/登录 → PostgreSQL(凭证) + Redis(网关地址/会话)
///   login-server(Go) → HTTP 转发 db_server → 验证登录 → 返回 gateway 地址
///   gateway_server → 转发消息到 scene_server
///
/// 客户端流程：
///   1. POST /api/register → 创建用户（PG 存 Argon2id 哈希 + Redis 写默认网关）
///   2. POST /api/login    → 校验密码（PG，兼容旧 MD5 并渐进升级）→ 返回网关地址 + 会话 token
///   3. POST /api/session/verify → 校验 token（网关/登录服调用；顶号/登出/过期均失败）
///   4. POST /api/logout   → 注销当前会话
///   5. 客户端携带 token 连接 gateway_server 进入游戏
///
/// 安全约束：
///   - 登录/注册按 IP 与用户名限流（固定 1 分钟窗口，超限 429）；
///   - 请求体仅接受 JSON（上限 8 KiB），不再支持 query string 传密码；
///   - Redis 只存 token 的 SHA-256 哈希，TTL 由 <session><ttl_sec> 配置。
class DbServer : public ServerApp
{
public:
    using HttpServer = gb::http::Server<gb::http::HTTP>;

    DbServer(int argc, char* argv[]);
    ~DbServer() override = default;

protected:
    int OnServerInit() override;
    void OnStopNetwork() override;
    int OnCleanup() override;
    /// 注入 db 自己的逻辑 Worker（框架标准扩展点，按 shard 分别创建）
    std::shared_ptr<gb::IWorkerLogic> CreateWorkerLogic(size_t shard_index,
                                                       size_t shard_count) override;

private:
    // HTTP 处理器入口。异步流程：PG/Redis 回调在 io_context 线程执行，
    // 与 HTTP 连接处理同一线程，可安全调用 res->send()。
    void HandleLogin(const std::shared_ptr<HttpServer::Response>& res,
                     std::string username, std::string password);
    void HandleRegister(const std::shared_ptr<HttpServer::Response>& res,
                        std::string username, std::string password);
    /// 校验 token：session:<hash> 存在且与 session_user:<username> 一致才通过。
    void HandleSessionVerify(const std::shared_ptr<HttpServer::Response>& res, std::string token);
    /// 注销会话（幂等）。
    void HandleLogout(const std::shared_ptr<HttpServer::Response>& res, std::string token);

private:
    HttpServer http_server_;
    /// 一个 PG 实例上的多 database 集群（user/game/order ...），
    /// 启动时按 resource/sql/ 目录建库并执行 migration；AuthService 持有其中 user 库的连接。
    std::shared_ptr<gb::db::PgCluster> pg_cluster_;
    /// Redis 网关地址/会话池（unique_ptr：构造需要 io_context 引用，OnServerInit 创建）。
    RedisConnectionPool* redis_pool_{nullptr}; // 进程级池归 gb::RedisRuntime 所有（assembly 初始化/关闭）
    /// 会话 token 有效期（秒），来自 <session><ttl_sec>，默认 86400。
    int64_t session_ttl_sec_{86400};
    /// 登录/注册限流器（仅在 HTTP 所在 io_context 线程访问）。
    gb::security::FixedWindowLimiter rate_limiter_;

    // ---- 业务模块（HTTP 与 NATS 两套入口共用共享依赖；RouteTable 按分片独立）----
    std::shared_ptr<gb::db::AuthService>   auth_service_;
    std::shared_ptr<gb::db::RouteStore>    route_store_;
    /// 片归属表 <cluster>:slices 与玩家场景位置 <cluster>:player_scene:<player_id>（游戏/场景经 NATS 代理读写）
    std::shared_ptr<gb::db::SceneStore>    scene_store_;
    std::shared_ptr<gb::PlayerPicker>      picker_;
    std::shared_ptr<gb::config::RuntimeConfig> runtime_cfg_;
    /// etcd 服务目录（/<cluster>/services/ 全量主键，shard 0 启动 watch）：
    /// route.pick 读其中 game 实例；HTTP 登录/会话校验读其中 gateway 实例。
    std::shared_ptr<gb::ServiceDirectory>      service_directory_;
    /// 从在线 game 的 -w 权重聚合各组权重并重建选组环（无 config.yml groups 段）。
    std::shared_ptr<gb::db::DynamicGroupRing>  group_ring_;
    /// 在线 gateway 目录（实时读 service_directory_ 快照，按玩家组归属选 gate）。
    std::shared_ptr<gb::db::IGatewayDirectory>  gateway_directory_;
    /// 每个逻辑 Worker 一片的 RouteTable + NATS 处理器
    gb::ShardSet<gb::db::DbShard>          shards_;
    /// 认证指标实例（HTTP 入口与 AuthService 共用同一份）
    gb::metrics::AuthMetrics               auth_metrics_;
};
} // export
