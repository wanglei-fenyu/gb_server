module;
#include <source_location>
#include <utility>
#include <vector>

#include <string>
#include <memory>
#include <functional>
#include <cstdint>
#include <asio.hpp>
#include <asio/error.hpp>
#include <map>
#include <mutex>
#include <set>
module gb.server.db.core;
import gb.base.config;
import gb.base.log;
import gb.base.metrics;
import gb.base.misc;
import gb.base.security;
import gb.contracts;
import gb.middleware.etcd;
import gb.middleware.postgres;
import gb.middleware.redis;
import gb.net.base;
namespace gb::db
{

AuthService::AuthService(std::shared_ptr<gb::PgConnectionGroup> db,
                         RedisConnectionPool* redis,
                         std::shared_ptr<IGatewayDirectory> gateways,
                         int64_t session_ttl_sec,
                         int db_instance_id,
                         gb::metrics::AuthMetrics metrics)
    : db_(std::move(db)), redis_(redis),
      gateways_(std::move(gateways)),
      session_ttl_sec_(session_ttl_sec),
      metrics_(std::move(metrics)),
      player_ids_(APP_DB, db_instance_id)
{
    if (!player_ids_.Valid())
        gb::log::Error(std::source_location::current(), "AuthService: 玩家 ID 生成器配置非法: {}", player_ids_.Error());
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
    const uint64_t player_id = player_ids_.Next();
    if (player_id == 0)
    {
        gb::log::Error(std::source_location::current(), "AuthService: 雪花玩家 ID 生成失败: {}", player_ids_.Error());
        if (cb) cb(RegisterResult{AuthCode::InternalError, CodeName(AuthCode::InternalError), 0});
        return;
    }

    std::vector<gb::DbValue> check{gb::DbValue(username)};
    db_->AsyncQuery("SELECT 1 FROM users WHERE username=$1", check,
        [this, username, password, player_id, cb](gb::DbResult result) {
            if (!result.is_ok())
            {
                gb::log::Error(std::source_location::current(), "AuthService: register check failed: {}", result.error().message);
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
                        gb::log::Error(std::source_location::current(), "AuthService: insert user failed");
                        if (cb) cb(RegisterResult{AuthCode::InternalError, CodeName(AuthCode::InternalError), 0});
                        return;
                    }
                    metrics_.OnRegistered();

                    // players 初始记录：注册即分配玩家 ID，登录时 game 才能加载数据
                    CreatePlayerRecord(username, player_id, 3,
                        [this, username, cb](uint64_t pid, bool ok) {
                            if (!ok)
                            {
                                if (cb) cb(RegisterResult{AuthCode::InternalError, CodeName(AuthCode::InternalError), 0});
                                return;
                            }
                            // 默认网关仅作缓存提示：从 etcd 在线快照按玩家所属组实时选；
                            // 此刻没有在线 gateway 也不拦注册，登录时会再次动态解析。
                            const std::string gateway =
                                gateways_ ? gateways_->PickForPlayer(pid) : std::string();
                            if (gateway.empty())
                            {
                                if (cb) cb(RegisterResult{AuthCode::Ok, "registered", pid});
                                return;
                            }
                            auto* conn = redis_ ? redis_->GetConnection() : nullptr;
                            if (!conn)
                            {
                                if (cb) cb(RegisterResult{AuthCode::InternalError, CodeName(AuthCode::InternalError), 0});
                                return;
                            }
                            conn->AsyncSet(gb::config::ClusterScoped("gateway:" + username), gateway,
                                [cb, pid](RedisError e) {
                                    if (e)
                                    {
                                        if (cb) cb(RegisterResult{AuthCode::InternalError, CodeName(AuthCode::InternalError), 0});
                                        return;
                                    }
                                    if (cb) cb(RegisterResult{AuthCode::Ok, "registered", pid});
                                });
                        });
                });
        });
}

void AuthService::CreatePlayerRecord(const std::string& username, uint64_t player_id,
                                     int attempts,
                                     std::function<void(uint64_t, bool)> done)
{
    std::vector<gb::DbValue> p{gb::DbValue(static_cast<int64_t>(player_id)),
                               gb::DbValue(username)};
    db_->AsyncQuery(
        "INSERT INTO players(player_id, username) VALUES($1, $2) ON CONFLICT DO NOTHING",
        p, [this, username, player_id, attempts, done](gb::DbResult pr) {
            if (!pr.is_ok())
            {
                gb::log::Error(std::source_location::current(), "AuthService: insert player failed: {}", pr.error().message);
                if (done) done(0, false);
                return;
            }
            if (pr.affected_rows() > 0)
            {
                if (done) done(player_id, true);
                return;
            }
            // 未插入：雪花 ID 撞车（概率极低）或 username 被并发占用；换一个 ID 重试
            if (attempts <= 1)
            {
                gb::log::Error(std::source_location::current(), "AuthService: insert player conflicted after retries username={}",
                          username);
                if (done) done(0, false);
                return;
            }
            const uint64_t next_id = player_ids_.Next();
            if (next_id == 0)
            {
                if (done) done(0, false);
                return;
            }
            CreatePlayerRecord(username, next_id, attempts - 1, done);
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
    std::vector<gb::DbValue> params{gb::DbValue(username)};
    db_->AsyncQuery(
        "SELECT u.password, p.player_id FROM users u "
        "JOIN players p ON p.username = u.username WHERE u.username=$1",
        params,
        [this, username, password, cb](gb::DbResult result) {
            if (!result.is_ok())
            {
                gb::log::Error(std::source_location::current(), "AuthService: login query failed: {}", result.error().message);
                if (cb) cb(LoginResult{AuthCode::InternalError, CodeName(AuthCode::InternalError)});
                return;
            }
            if (result.rows_count() == 0)
            {
                gb::security::PasswordHasher::Verify(password,
                    gb::security::PasswordHasher::DummyHash());
                metrics_.OnLoginFailed();
                if (cb) cb(LoginResult{AuthCode::InvalidCredentials, CodeName(AuthCode::InvalidCredentials)});
                return;
            }
            gb::DbRow   row = result.next();
            std::string stored(row["password"].as_string());
            const uint64_t player_id = static_cast<uint64_t>(row["player_id"].as_int64());
            const auto  vr = gb::security::PasswordHasher::Verify(password, stored);
            if (vr == gb::security::PasswordVerifyResult::Failed)
            {
                metrics_.OnLoginFailed();
                if (cb) cb(LoginResult{AuthCode::InvalidCredentials, CodeName(AuthCode::InvalidCredentials)});
                return;
            }
            if (player_id == 0)
            {
                gb::log::Error(std::source_location::current(), "AuthService: players 记录缺失或 player_id 非法 username={}", username);
                metrics_.OnLoginFailed();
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
                                gb::log::Warn(std::source_location::current(), "AuthService: rehash upgrade failed for {}: {}", username, r.error().message);
                        });
                }
            }
            // 只验密并生成 token：会话在整条登录链（选路 → game 就绪 → route.set）
            // 成功后由 ActivateSession 写入；中途失败不会作废旧会话。
            const std::string token = gb::security::GenerateSessionToken();
            if (token.empty())
            {
                if (cb) cb(LoginResult{AuthCode::InternalError, CodeName(AuthCode::InternalError)});
                return;
            }
            metrics_.OnLoginSuccess();
            LoginResult r;
            r.code       = AuthCode::Ok;
            r.message    = CodeName(AuthCode::Ok);
            r.player_id  = player_id;
            r.token      = token;
            r.expires_in = session_ttl_sec_;
            if (cb) cb(r);
        });
}

void AuthService::ActivateSession(const std::string& username, uint64_t player_id, uint64_t epoch,
                                  const std::string& token, ActivateCb cb,
                                  const std::string& route_key)
{
    auto fail = [cb](AuthCode code) {
        if (cb) cb(ActivateResult{code, CodeName(code), 0, 0});
    };
    // epoch=0 仅用于兼容不经过选路的直连 HTTP 登录入口；选路登录必须带路由键做原子校验。
    if (username.empty() || player_id == 0 ||
        !gb::security::IsWellFormedSessionToken(token) ||
        (epoch != 0 && route_key.empty()))
    {
        fail(AuthCode::InvalidInput);
        return;
    }
    auto* conn = redis_ ? redis_->GetConnection() : nullptr;
    if (!conn)
    {
        fail(AuthCode::InternalError);
        return;
    }
    const std::string token_hash = gb::security::HashSessionToken(token);
    if (token_hash.empty())
    {
        fail(AuthCode::InternalError);
        return;
    }

    // 一次 EVAL 原子写两把 key：任一步失败都不会把 session_user
    // 指向一个不存在的 session；旧 token 因指针被切换而立即失效。
    // epoch!=0 时先校验路由 JSON 的归属与 epoch，避免「先 AsyncGet 校验、后 EVAL 写入」
    // 之间发生并发顶号，把旧 token 写成当前会话。
    // 边界：Redis Lua/cjson 用 double 比较数值；epoch=(毫秒<<8)|db 实例号，当前约 4.5e14，
    // 约公元 3085 年前仍 < 2^53，能精确比较。
    static const std::string kScript =
        "if ARGV[4] ~= '0' then "
        "  local v = redis.call('GET', KEYS[3]) "
        "  if not v then return 0 end "
        "  local ok, obj = pcall(cjson.decode, v) "
        "  if not ok or type(obj) ~= 'table' then return 0 end "
        "  if tonumber(obj['epoch']) ~= tonumber(ARGV[4]) "
        "     or tonumber(obj['player_id']) ~= tonumber(ARGV[5]) "
        "     or obj['username'] ~= ARGV[1] then return 0 end "
        "end "
        "redis.call('SET', KEYS[1], ARGV[1], 'EX', ARGV[3]) "
        "redis.call('SET', KEYS[2], ARGV[2], 'EX', ARGV[3]) "
        "return 1";
    const std::vector<std::string> keys{
        gb::config::ClusterScoped("session:" + token_hash),
        gb::config::ClusterScoped("session_user:" + username),
        gb::config::ClusterScoped("player_route:" + std::to_string(player_id)),
    };
    const std::vector<std::string> args{
        username,
        token_hash,
        std::to_string(session_ttl_sec_),
        std::to_string(epoch),
        std::to_string(player_id),
    };
    conn->AsyncEval(kScript, keys, args,
        [this, cb, username, player_id, epoch](RedisError err, RedisValue v) {
            if (err || v.is_error())
            {
                gb::log::Error(std::source_location::current(),
                               "AuthService: activate session failed username={} player={} epoch={} err={}",
                               username, player_id, epoch,
                               err ? err.message : std::string("redis error reply"));
                if (cb) cb(ActivateResult{AuthCode::InternalError, CodeName(AuthCode::InternalError), 0, 0});
                return;
            }
            if (v.as_int() == 0)
            {
                if (cb) cb(ActivateResult{AuthCode::RouteMismatch, CodeName(AuthCode::RouteMismatch), 0, 0});
                return;
            }
            metrics_.OnSessionIssued();
            ActivateResult r;
            r.code      = AuthCode::Ok;
            r.message   = CodeName(AuthCode::Ok);
            r.player_id = player_id;
            r.epoch     = epoch;
            if (cb) cb(r);
        });
}

void AuthService::VerifySession(const std::string& token, uint64_t expected_player_id,
                                VerifyCb cb)
{
    auto fail = [cb](AuthCode code) {
        if (cb)
            cb(VerifyResult{code, CodeName(code), 0, {}});
    };
    if (!gb::security::IsWellFormedSessionToken(token))
    {
        fail(AuthCode::InvalidSession);
        return;
    }
    auto* conn = redis_ ? redis_->GetConnection() : nullptr;
    if (!conn)
    {
        fail(AuthCode::InternalError);
        return;
    }
    const std::string token_hash = gb::security::HashSessionToken(token);
    if (token_hash.empty())
    {
        fail(AuthCode::InternalError);
        return;
    }
    conn->AsyncGet(gb::config::ClusterScoped("session:" + token_hash),
        [this, token_hash, expected_player_id, cb, fail](RedisError err, std::string username) {
            if (err)
            {
                gb::log::Warn(std::source_location::current(), "AuthService: verify session lookup failed: {}", err.message);
                fail(AuthCode::InternalError);
                return;
            }
            if (username.empty())
            {
                fail(AuthCode::InvalidSession);
                return;
            }
            auto* c2 = redis_ ? redis_->GetConnection() : nullptr;
            if (!c2)
            {
                fail(AuthCode::InternalError);
                return;
            }
            c2->AsyncGet(gb::config::ClusterScoped("session_user:" + username),
                [this, username, token_hash, expected_player_id, cb, fail](RedisError err, std::string active_hash) {
                    if (err)
                    {
                        gb::log::Warn(std::source_location::current(), "AuthService: verify active session lookup failed: {}", err.message);
                        fail(AuthCode::InternalError);
                        return;
                    }
                    // 顶号 / 登出 / 过期：只有当前有效会话哈希匹配才通过
                    if (active_hash.empty() ||
                        !gb::security::ConstantTimeEquals(active_hash, token_hash))
                    {
                        fail(AuthCode::InvalidSession);
                        return;
                    }
                    if (!db_)
                    {
                        fail(AuthCode::InternalError);
                        return;
                    }
                    std::vector<gb::DbValue> params{gb::DbValue(username)};
                    db_->AsyncQuery("SELECT player_id FROM players WHERE username=$1",
                        params,
                        [cb, fail, username, expected_player_id](gb::DbResult result) {
                            if (!result.is_ok())
                            {
                                gb::log::Warn(std::source_location::current(), "AuthService: verify player lookup failed: {}", result.error().message);
                                fail(AuthCode::InternalError);
                                return;
                            }
                            if (result.rows_count() == 0)
                            {
                                fail(AuthCode::InvalidSession);
                                return;
                            }
                            gb::DbRow row = result.next();
                            const uint64_t player_id =
                                static_cast<uint64_t>(row["player_id"].as_int64());
                            if (player_id == 0 ||
                                (expected_player_id != 0 && player_id != expected_player_id))
                            {
                                fail(AuthCode::InvalidSession);
                                return;
                            }
                            VerifyResult ok;
                            ok.code      = AuthCode::Ok;
                            ok.message   = CodeName(AuthCode::Ok);
                            ok.player_id = player_id;
                            ok.username  = username;
                            if (cb) cb(ok);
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
