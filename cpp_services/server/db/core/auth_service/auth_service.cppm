// ============================================================================
// gb.server.db.core : auth_service — PlayerData 与 AuthService 注册/登录/加载
// ============================================================================
module;
#include <cstdint>
#include <string>
#include <memory>
#include <functional>

export module gb.server.db.core : auth_service;
import gb.base.metrics;
import gb.base.misc;
import gb.middleware.etcd;
import gb.middleware.postgres;
import gb.middleware.redis;
import gb.net.base;
import :auth_types;
import :gateway_directory;
export {
// ============================================================================
// server/db/core/auth_service/auth_service.cppm — 账号/会话/玩家数据的业务逻辑（无 HTTP 依赖）
//
// HTTP 与 NATS 两套入口共用本类：所有结果通过回调返回结构化值，
// 不出现 HttpServer::Response，便于独立替换入口与编写单测。
// ============================================================================


namespace gb::db
{

struct PlayerData
{
    uint64_t    player_id{0};
    std::string username;
    int         level{1};
    int64_t     exp{0};
};

class AuthService
{
public:
    using RegisterCb = std::function<void(const RegisterResult&)>;
    using LoginCb    = std::function<void(const LoginResult&)>;
    using ActivateCb = std::function<void(const ActivateResult&)>;
    using LoadCb     = std::function<void(int code, const PlayerData&)>;
    using VerifyCb   = std::function<void(const VerifyResult&)>;

    AuthService(std::shared_ptr<gb::PgConnectionGroup> db,
                RedisConnectionPool* redis,
                std::shared_ptr<IGatewayDirectory> gateways,
                int64_t session_ttl_sec,
                int db_instance_id,
                gb::metrics::AuthMetrics metrics = {});

    /// 注册：校验 → 查重 → 雪花分配玩家 ID → Argon2id → 写 users + players → 记录在线网关提示。
    void Register(const std::string& username, const std::string& password, RegisterCb cb);
    /// 登录：校验密码（含旧哈希渐进升级）→ 按 username 查 players 取 player_id → 签发会话。
    /// 登录验密（不写会话）：校验密码 → 查 players 拿 player_id → 生成 token。
    /// 整条登录链成功后由 ActivateSession 激活会话；中途失败时旧会话保持有效。
    void Login(const std::string& username, const std::string& password, LoginCb cb);
    /// 激活会话（登录链最后一步）：用一次 Redis Lua 原子写 session:<hash> 与
    /// session_user:<username>（旧 token 立即失效）。
    /// epoch!=0 时必须传 route_key（<cluster>:player_route:<player_id>），Lua 在同一原子
    /// 操作内校验路由 JSON 的 player_id/username/epoch 与本次请求一致，防止先查后写期间
    /// 被并发顶号覆盖；不一致返回 AuthCode::RouteMismatch。epoch==0 仅用于兼容旧的
    /// 直连 HTTP 登录入口（无选路、无路由键）。
    void ActivateSession(const std::string& username, uint64_t player_id, uint64_t epoch,
                         const std::string& token, ActivateCb cb,
                         const std::string& route_key = {});
    /// 加载玩家数据（players 表；无记录时返回初始数据，本次只跑通流程）。
    void LoadPlayer(uint64_t player_id, const std::string& username, LoadCb cb);

    /// 校验会话 token：格式合法、session:<hash> 存在、且仍是 session_user:<username>
    /// 指向的当前有效哈希（顶号/登出/过期即失效）；再按 username 查 players 拿权威
    /// player_id。expected_player_id 非 0 时要求与 token 归属玩家一致。
    void VerifySession(const std::string& token, uint64_t expected_player_id, VerifyCb cb);

    // 建表 DDL 已迁到 resource/sql/user/V001__init.sql，由 PgCluster 在启动时按版本执行。
    // 以后改表结构只改 SQL 文件，本类不再持有任何 DDL。

private:

    /// 写 players 初始记录；ON CONFLICT 未插入（极低概率的雪花 ID 撞车）时换号重试。
    void CreatePlayerRecord(const std::string& username, uint64_t player_id, int attempts,
                            std::function<void(uint64_t player_id, bool ok)> done);

    std::shared_ptr<gb::PgConnectionGroup> db_;
    RedisConnectionPool*              redis_{nullptr};
    /// 在线 gateway 目录（etcd 服务发现快照）：探测 Redis 里的地址是否仍在线并实时重选。
    std::shared_ptr<IGatewayDirectory> gateways_;
    int64_t                           session_ttl_sec_{86400};
    gb::metrics::AuthMetrics          metrics_;
    /// 玩家 ID 生成器：服务类型 APP_DB + 本进程实例号（进程内线程安全，见 misc/snowflake.h）。
    gb::Snowflake                     player_ids_;
};

} // namespace gb::db
} // export
