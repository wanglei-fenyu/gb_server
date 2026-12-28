#pragma once
// ============================================================================
// server/db_server/auth_service.h — 账号/会话/玩家数据的业务逻辑（无 HTTP 依赖）
//
// HTTP 与 NATS 两套入口共用本类：所有结果通过回调返回结构化值，
// 不出现 HttpServer::Response，便于独立替换入口与编写单测。
// ============================================================================
#include "auth_logic.h"
#include "gateway_directory.h"
#include "middleware/postgres/pg_connection_group.h"
#include "middleware/redis/redis_pool.h"
#include "observability/metric_auth.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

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
    using LoadCb     = std::function<void(int code, const PlayerData&)>;

    AuthService(std::shared_ptr<gb::PgConnectionGroup> db,
                RedisConnectionPool* redis,
                std::shared_ptr<IGatewayDirectory> gateways,
                int64_t session_ttl_sec,
                gb::metrics::AuthMetrics metrics = {});

    /// 注册：校验 → 查重 → Argon2id → 写 users + players 初始记录 → 记录当前在线网关提示。
    void Register(const std::string& username, const std::string& password, RegisterCb cb);
    /// 登录：校验密码（含旧哈希渐进升级）→ 签发会话 token → 返回网关地址。
    void Login(const std::string& username, const std::string& password, LoginCb cb);
    /// 加载玩家数据（players 表；无记录时返回初始数据，本次只跑通流程）。
    void LoadPlayer(uint64_t player_id, const std::string& username, LoadCb cb);

    // 建表 DDL 已迁到 res/sql/user/V001__init.sql，由 PgCluster 在启动时按版本执行。
    // 以后改表结构只改 SQL 文件，本类不再持有任何 DDL。

private:
    void IssueSession(std::string username, uint64_t player_id, LoginCb cb);

    std::shared_ptr<gb::PgConnectionGroup> db_;
    RedisConnectionPool*              redis_{nullptr};
    /// 在线 gateway 目录（etcd 服务发现快照）：探测 Redis 里的地址是否仍在线并实时重选。
    std::shared_ptr<IGatewayDirectory> gateways_;
    int64_t                           session_ttl_sec_{86400};
    gb::metrics::AuthMetrics          metrics_;
};

} // namespace gb::db
