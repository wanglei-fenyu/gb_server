// ============================================================================
// gb.server.db.app : application — DbWorkerLogic 与 DbServer
// ============================================================================
module;
#include <asio.hpp>
#include <asio/error.hpp>
#include <atomic>
#include <mutex>
#include <unordered_map>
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
    ~DbServer() override;

protected:
    int OnServerInit() override;
    void OnStopNetwork() override;
    int OnCleanup() override;
    /// 注入 db 自己的逻辑 Worker（框架标准扩展点，按 shard 分别创建）
    std::shared_ptr<gb::IWorkerLogic> CreateWorkerLogic(size_t shard_index,
                                                       size_t shard_count) override;

private:
    /// 已序列化、等待在 HTTP 固定 io_context 上写回的 JSON 响应。
    /// Redis/PG 回调线程只负责序列化与投递；真正 write+send 由 HTTP 线程或停服 flush 执行。
    struct PendingJsonResponse
    {
        std::shared_ptr<HttpServer::Response> res;
        gb::http::StatusCode                 status{gb::http::StatusCode::success_ok};
        std::string                          body;
    };

    /// 统一 JSON 应答：序列化后把 write+send 投递到 HTTP 所在的固定 io_context。
    /// HTTP 线程自己调用时就地写回；Redis/PG 回调可能位于共享 IO 池的任意线程，
    /// 直接 res->write()/send() 会跨线程改 HTTP 连接的 streambuf/socket/timer。
    /// 异步投递的响应登记在 pending_json_，停服时由 FlushPendingJson() 兜底写回。
    template <typename Body>
    void SendJson(const std::shared_ptr<HttpServer::Response>& res,
                  gb::http::StatusCode status,
                  const Body& body)
    {
        if (!res)
            return;
        const std::string json = gb::http::ToJson(body);
        gb::IoService*    io   = http_io_;
        if (io == nullptr || io->get_executor().running_in_this_thread())
        {
            res->write(status, json, {{"Content-Type", "application/json"}});
            res->send();
            return;
        }
        auto pending    = std::make_shared<PendingJsonResponse>();
        pending->res    = res;
        pending->status = status;
        pending->body   = json;
        const uint64_t id = next_json_send_id_.fetch_add(1, std::memory_order_relaxed) + 1;
        {
            std::lock_guard<std::mutex> lock(pending_json_mutex_);
            pending_json_.emplace(id, pending);
        }
        // 捕获 pending（内含 shared_ptr<Response>/状态/已序列化 body）；lambda 只在 HTTP
        // io_context 线程执行，或停服后随 io_context 析构销毁（不再触摸 DbServer 状态）。
        Asio::post(*io, [this, id, pending]() {
            {
                std::lock_guard<std::mutex> lock(pending_json_mutex_);
                if (pending_json_.erase(id) == 0)
                    return; // 停服 flush 已就地写回
            }
            pending->res->write(pending->status, pending->body,
                                {{"Content-Type", "application/json"}});
            pending->res->send();
        });
    }

    /// 停服兜底：IO 线程已 join 后，把尚未在 HTTP io_context 上执行的响应就地写回，
    /// 保证 Response 在 http_server_ 销毁前完成发送（sent_ 置位），不会残留未发送对象。
    void FlushPendingJson();

    // HTTP 处理器入口。异步流程：PG/Redis 回调可能在共享 IO 池的任意线程执行，
    // 对 HTTP 连接的写回统一经 SendJson 投递到 HTTP 固定 io_context。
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
    /// HTTP 固定 io_context（OnServerInit 设置；由 ServerApp::server_ 的 IO 池持有，
    /// 生命周期覆盖 DB 服务整个运行期与停服清理阶段）。
    gb::IoService* http_io_{nullptr};
    /// 已投递、尚未写回的 JSON 响应（回调线程写入，HTTP 线程/停服 flush 移除并发送）。
    std::mutex                                                          pending_json_mutex_;
    std::unordered_map<uint64_t, std::shared_ptr<PendingJsonResponse>> pending_json_;
    std::atomic<uint64_t>                                               next_json_send_id_{0};
    /// 一个 PG 实例上的多 database 集群（user/game/order ...），
    /// 启动时按 resource/sql/ 目录建库并执行 migration；AuthService 持有其中 user 库的连接。
    std::shared_ptr<gb::db::PgCluster> pg_cluster_;
    /// 进程级 RedisRuntime 池的原始指针（assembly 初始化；停服阶段 1 仅静默、阶段 4 才释放，
    /// 因此本指针在整个运行期与 Worker 排空阶段都有效）。
    RedisConnectionPool* redis_pool_{nullptr};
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
