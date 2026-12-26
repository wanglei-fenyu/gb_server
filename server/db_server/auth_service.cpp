#include "auth_service.h"

#include "middleware/postgres/db_result.h"
#include "middleware/postgres/db_value.h"
#include "observability/metrics.h"
#include "security/password_hasher.h"
#include "security/token.h"
#include "log/log.h"

#include <utility>
#include <vector>

namespace gb::db
{

AuthService::AuthService(std::shared_ptr<gb::PgConnection> db,
                         RedisConnectionPool* redis,
                         std::string default_gateway,
                         int64_t session_ttl_sec)
    : db_(std::move(db)), redis_(redis),
      default_gateway_(std::move(default_gateway)),
      session_ttl_sec_(session_ttl_sec)
{
}

const char* AuthService::CreatePlayersTableSql()
{
    return "CREATE TABLE IF NOT EXISTS players ("
           "player_id BIGINT PRIMARY KEY, "
           "username TEXT NOT NULL UNIQUE, "
           "level INT NOT NULL DEFAULT 1, "
           "exp BIGINT NOT NULL DEFAULT 0, "
           "created_at TIMESTAMPTZ NOT NULL DEFAULT now())";
}

void AuthService::Register(const std::string& username, const std::string& password,
                           RegisterCb cb)
{
    std::string err;
    if (!ValidateUsername(username, err) || !ValidatePassword(password, err))
    {
        if (cb) cb(RegisterResult{AuthCode::InvalidInput, err, 0});
        return;
    }
    const uint64_t player_id = MakePlayerId(username);

    std::vector<gb::DbValue> check{gb::DbValue(username)};
    db_->AsyncQuery("SELECT 1 FROM users WHERE username=$1", check,
        [this, username, password, player_id, cb](gb::DbResult result) {
            if (!result.is_ok())
            {
                LOG_ERROR("AuthService: register check failed: {}", result.error().message);
                if (cb) cb(RegisterResult{AuthCode::InternalError, CodeName(AuthCode::InternalError), 0});
                return;
            }
            if (result.rows_count() > 0)
            {
                if (cb) cb(RegisterResult{AuthCode::UserExists, CodeName(AuthCode::UserExists), 0});
                return;
            }
            const std::string hash = gb::security::PasswordHasher::Hash(password);
            if (hash.empty())
            {
                if (cb) cb(RegisterResult{AuthCode::InternalError, CodeName(AuthCode::InternalError), 0});
                return;
            }
            std::vector<gb::DbValue> insert{gb::DbValue(username), gb::DbValue(hash)};
            db_->AsyncQuery("INSERT INTO users(username, password) VALUES($1, $2)", insert,
                [this, username, player_id, cb](gb::DbResult r) {
                    if (!r.is_ok() || r.affected_rows() == 0)
                    {
                        LOG_ERROR("AuthService: insert user failed");
                        if (cb) cb(RegisterResult{AuthCode::InternalError, CodeName(AuthCode::InternalError), 0});
                        return;
                    }
                    gb::metrics::Registry::Instance().Inc("gb_auth_register_total");

                    // players 初始记录：注册即分配玩家 ID，登录时 game 才能加载数据
                    std::vector<gb::DbValue> p{gb::DbValue(static_cast<int64_t>(player_id)),
                                               gb::DbValue(username)};
                    db_->AsyncQuery(
                        "INSERT INTO players(player_id, username) VALUES($1, $2) ON CONFLICT DO NOTHING",
                        p, [this, username, player_id, cb](gb::DbResult pr) {
                            if (!pr.is_ok())
                            {
                                LOG_ERROR("AuthService: insert player failed: {}", pr.error().message);
                                if (cb) cb(RegisterResult{AuthCode::InternalError, CodeName(AuthCode::InternalError), 0});
                                return;
                            }
                            auto* conn = redis_ ? redis_->GetConnection() : nullptr;
                            if (!conn)
                            {
                                if (cb) cb(RegisterResult{AuthCode::InternalError, CodeName(AuthCode::InternalError), 0});
                                return;
                            }
                            // 默认网关仅作兜底；game 登录成功后会覆盖为真实选出的 gate
                            conn->AsyncSet("gateway:" + username, default_gateway_,
                                [cb, player_id](RedisError e) {
                                    if (e)
                                    {
                                        if (cb) cb(RegisterResult{AuthCode::InternalError, CodeName(AuthCode::InternalError), 0});
                                        return;
                                    }
                                    if (cb) cb(RegisterResult{AuthCode::Ok, "registered", player_id});
                                });
                        });
                });
        });
}

void AuthService::Login(const std::string& username, const std::string& password, LoginCb cb)
{
    std::string err;
    if (!ValidateUsername(username, err) || !ValidatePassword(password, err))
    {
        if (cb) cb(LoginResult{AuthCode::InvalidInput, err});
        return;
    }
    const uint64_t player_id = MakePlayerId(username);
    std::vector<gb::DbValue> params{gb::DbValue(username)};
    db_->AsyncQuery("SELECT password FROM users WHERE username=$1", params,
        [this, username, password, player_id, cb](gb::DbResult result) {
            if (!result.is_ok())
            {
                LOG_ERROR("AuthService: login query failed: {}", result.error().message);
                if (cb) cb(LoginResult{AuthCode::InternalError, CodeName(AuthCode::InternalError)});
                return;
            }
            if (result.rows_count() == 0)
            {
                gb::security::PasswordHasher::Verify(password,
                    gb::security::PasswordHasher::DummyHash());
                gb::metrics::Registry::Instance().Inc("gb_auth_login_failed_total");
                if (cb) cb(LoginResult{AuthCode::InvalidCredentials, CodeName(AuthCode::InvalidCredentials)});
                return;
            }
            gb::DbRow   row = result.next();
            std::string stored(row["password"].as_string());
            const auto  vr = gb::security::PasswordHasher::Verify(password, stored);
            if (vr == gb::security::PasswordVerifyResult::Failed)
            {
                gb::metrics::Registry::Instance().Inc("gb_auth_login_failed_total");
                if (cb) cb(LoginResult{AuthCode::InvalidCredentials, CodeName(AuthCode::InvalidCredentials)});
                return;
            }
            if (vr == gb::security::PasswordVerifyResult::OkNeedsRehash)
            {
                const std::string new_hash = gb::security::PasswordHasher::Hash(password);
                if (!new_hash.empty())
                {
                    std::vector<gb::DbValue> up{gb::DbValue(new_hash), gb::DbValue(username)};
                    db_->AsyncQuery("UPDATE users SET password=$1 WHERE username=$2", up,
                        [username](gb::DbResult r) {
                            if (!r.is_ok())
                                LOG_WARN("AuthService: rehash upgrade failed for {}: {}", username, r.error().message);
                        });
                }
            }
            IssueSession(username, player_id, cb);
        });
}

void AuthService::IssueSession(std::string username, uint64_t player_id, LoginCb cb)
{
    auto* conn = redis_ ? redis_->GetConnection() : nullptr;
    if (!conn)
    {
        if (cb) cb(LoginResult{AuthCode::InternalError, CodeName(AuthCode::InternalError)});
        return;
    }
    conn->AsyncGet("gateway:" + username,
        [this, username, player_id, cb](RedisError err, std::string gateway) {
            if (err || gateway.empty())
            {
                if (cb) cb(LoginResult{AuthCode::GatewayNotFound, CodeName(AuthCode::GatewayNotFound)});
                return;
            }
            const std::string token      = gb::security::GenerateSessionToken();
            const std::string token_hash = gb::security::HashSessionToken(token);
            if (token.empty() || token_hash.empty())
            {
                if (cb) cb(LoginResult{AuthCode::InternalError, CodeName(AuthCode::InternalError)});
                return;
            }
            auto* c = redis_ ? redis_->GetConnection() : nullptr;
            if (!c)
            {
                if (cb) cb(LoginResult{AuthCode::InternalError, CodeName(AuthCode::InternalError)});
                return;
            }
            const int64_t ttl = session_ttl_sec_;
            c->AsyncSetEx("session:" + token_hash, username, ttl,
                [this, username, player_id, cb, token, token_hash, gateway, ttl](RedisError e) {
                    if (e)
                    {
                        if (cb) cb(LoginResult{AuthCode::InternalError, CodeName(AuthCode::InternalError)});
                        return;
                    }
                    auto* c2 = redis_ ? redis_->GetConnection() : nullptr;
                    if (!c2)
                    {
                        if (cb) cb(LoginResult{AuthCode::InternalError, CodeName(AuthCode::InternalError)});
                        return;
                    }
                    c2->AsyncSetEx("session_user:" + username, token_hash, ttl,
                        [cb, token, gateway, ttl, player_id](RedisError e2) {
                            if (e2)
                            {
                                if (cb) cb(LoginResult{AuthCode::InternalError, CodeName(AuthCode::InternalError)});
                                return;
                            }
                            gb::metrics::Registry::Instance().Inc("gb_auth_login_success_total");
                            gb::metrics::Registry::Instance().Inc("gb_auth_session_issued_total");
                            LoginResult r;
                            r.code        = AuthCode::Ok;
                            r.message     = "ok";
                            r.player_id   = player_id;
                            r.token       = token;
                            r.gateway     = gateway;
                            r.expires_in  = ttl;
                            if (cb) cb(r);
                        });
                });
        });
}

void AuthService::LoadPlayer(uint64_t player_id, const std::string& username, LoadCb cb)
{
    std::vector<gb::DbValue> params{gb::DbValue(static_cast<int64_t>(player_id))};
    db_->AsyncQuery("SELECT player_id, username, level, exp FROM players WHERE player_id=$1",
        params, [cb, player_id, username](gb::DbResult result) {
            PlayerData d;
            d.player_id = player_id;
            d.username  = username;
            if (!result.is_ok())
            {
                if (cb) cb(-1, d);
                return;
            }
            if (result.rows_count() == 0)
            {
                // 本次只跑通流程：无记录返回初始数据
                if (cb) cb(0, d);
                return;
            }
            gb::DbRow row = result.next();
            d.username    = std::string(row["username"].as_string());
            d.level       = static_cast<int>(row["level"].as_int64());
            d.exp         = row["exp"].as_int64();
            if (cb) cb(0, d);
        });
}

} // namespace gb::db
