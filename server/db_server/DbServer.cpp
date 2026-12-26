#include "DbServer.h"
#include "app/types.h"
#include "misc/config_value.h"
#include "misc/res_path.h"
#include "misc/util_string.h"
#include "network/http/json_response.h"
#include "network/http/status_code.hpp"
#include "observability/metrics.h"
#include "security/credentials.h"
#include "security/crypto_util.h"
#include "security/password_hasher.h"
#include "security/token.h"
#include <glaze/glaze.hpp>
#include "misc/config_loader.h"
#include <chrono>
#include <cstdint>
#include <utility>

/// POST /api/login 与 /api/register 的 JSON 请求体。
/// glaze 反射要求外部链接，故定义在全局命名空间。
struct LoginBody
{
    std::string username;
    std::string password;
};

/// POST /api/session/verify 与 /api/logout 的 JSON 请求体。
struct TokenBody
{
    std::string token;
};

/// POST /api/login 成功时返回的 data。
struct LoginData
{
    std::string gateway;
    std::string token;
    int64_t     expires_in;
};

/// POST /api/session/verify 成功时返回的 data。
struct SessionData
{
    std::string username;
    std::string gateway;
};

namespace
{

using gb::http::ApiResponse;
using gb::http::DataResponse;
using gb::http::SendJson;

/// 认证接口限流参数（固定 1 分钟窗口，按 IP / 用户名维度）。
constexpr int     kLoginPerIpPerMin      = 30;
constexpr int     kLoginPerUserPerMin    = 10;
constexpr int     kRegisterPerIpPerMin   = 10;
constexpr int64_t kRateWindowMs          = 60000;
/// 认证接口请求体上限（账号密码 / token JSON 都很小，防止超大包打满内存）
constexpr size_t  kMaxBodyBytes          = 8192;
/// 登录时用户名长度上限（仅防超大输入；注册时的用户名规则由 ValidateUsername 约束）
constexpr size_t  kMaxLoginUsernameLen   = 64;

int64_t NowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

/// 解析 JSON 请求体（仅接受 JSON，不再支持 query string，避免口令进入访问日志/代理日志）。
template <typename T>
bool ParseJsonBody(const std::shared_ptr<gb::http::Server<gb::http::HTTP>::Request>& req, T& out)
{
    const std::string body = req->content.string();
    if (body.empty() || body.size() > kMaxBodyBytes)
        return false;
    auto parsed = glz::read_json<T>(body);
    if (!parsed)
        return false;
    out = std::move(*parsed);
    return true;
}

/// 从 config.yml 的 session: 段加载会话配置（缺省 ttl_sec=86400）。
bool LoadSessionConfig(int64_t& ttl_sec, std::string& err)
{
    ttl_sec = 86400;
    auto* loader = gb::config::ConfigLoader::Instance();
    if (!loader->Load(err))
        return false;
    int v = 0;
    if (!loader->GetInt("session.ttl_sec", v, 60, 2592000, err, false))
        return false;
    if (v > 0)
        ttl_sec = v;
    return true;
}

/// 从 config.yml 的 pgsql: 段加载并校验 PG 配置。
bool LoadDbConfig(gb::DbConfig& cfg, std::string& err)
{
    auto* loader = gb::config::ConfigLoader::Instance();
    if (!loader->Load(err))
        return false;

    auto text = [&](const std::string& path) -> std::string {
        std::string v;
        (void)loader->GetString(path, v, err, false);
        return v;
    };

    cfg = gb::DbConfig{};
    cfg.host = text("pgsql.host");
    if (cfg.host.empty())
    {
        err = "config.yml: pgsql.host 缺失或为空";
        return false;
    }
    const std::string port_str = text("pgsql.port");
    if (!port_str.empty())
    {
        if (!strutil::parse_port(port_str, cfg.port))
        {
            err = "config.yml: pgsql.port 非法: \"" + port_str + "\"（应为 1..65535）";
            return false;
        }
    }
    else
        cfg.port = gb::DbConfig::DefaultPort(gb::DbType::POSTGRESQL);
    cfg.user     = text("pgsql.user");
    cfg.database = text("pgsql.database");
    if (cfg.user.empty())
    {
        err = "config.yml: pgsql.user 缺失或为空";
        return false;
    }
    if (cfg.database.empty())
    {
        err = "config.yml: pgsql.database 缺失或为空";
        return false;
    }
    // ${KEY} 已在加载阶段展开；ResolveSecret 另外支持 file:PATH / env:VAR，并拒绝空口令
    {
        const std::string raw_password = text("pgsql.password");
        std::string       pwd_err;
        if (!gb::config::ResolveSecret(raw_password, cfg.password, pwd_err))
        {
            err = "config.yml: pgsql.password: " + pwd_err;
            return false;
        }
    }
    bool use_ssl = false;
    if (loader->GetBool("pgsql.use_ssl", use_ssl, err, false))
        cfg.use_ssl = use_ssl;
    else
        return false;
    int timeout = 0;
    if (!loader->GetInt("pgsql.connect_timeout", timeout, 1, 600, err, false))
        return false;
    if (timeout > 0)
        cfg.connect_timeout_sec = timeout;
    err.clear();
    return true;
}

/// 从 config.yml 的 redis: 段加载并校验 Redis 配置。
bool LoadRedisConfig(RedisConfig& cfg, std::string& err)
{
    auto* loader = gb::config::ConfigLoader::Instance();
    if (!loader->Load(err))
        return false;

    auto text = [&](const std::string& path) -> std::string {
        std::string v;
        (void)loader->GetString(path, v, err, false);
        return v;
    };

    cfg = RedisConfig{};
    cfg.host = text("redis.host");
    if (cfg.host.empty())
    {
        err = "config.yml: redis.host 缺失或为空";
        return false;
    }
    const std::string port_str = text("redis.port");
    if (!port_str.empty())
    {
        if (!strutil::parse_port(port_str, cfg.port))
        {
            err = "config.yml: redis.port 非法: \"" + port_str + "\"（应为 1..65535）";
            return false;
        }
    }
    else
        cfg.port = 6379;

    {
        const std::string raw_password = text("redis.password");
        cfg.password.clear();
        if (!raw_password.empty())
        {
            std::string pwd_err;
            if (!gb::config::ResolveSecret(raw_password, cfg.password, pwd_err))
            {
                err = "config.yml: redis.password: " + pwd_err;
                return false;
            }
        }
        auto is_loopback = [](const std::string& h) {
            return h == "127.0.0.1" || h == "localhost" || h == "::1";
        };
        if (cfg.password.empty() && !is_loopback(cfg.host))
        {
            err = "config.yml: redis.password 为空：非本机 Redis（" + cfg.host +
                  "）必须配置密码（在 .env 中设置 GB_REDIS_PASSWORD）";
            return false;
        }
    }

    auto parse_int_field = [&](const std::string& path, int& out, int lo, int hi) -> bool {
        int v = 0;
        if (!loader->GetInt(path, v, lo, hi, err, false))
            return false;
        if (v != 0 || loader->Has(path))
            out = v;
        return true;
    };
    if (!parse_int_field("redis.db", cfg.db_index, 0, 15))
        return false;
    if (!parse_int_field("redis.pool_size", cfg.pool_size, 1, 64))
        return false;
    if (!parse_int_field("redis.timeout", cfg.timeout_ms, 100, 600000))
        return false;
    err.clear();
    return true;
}

} // namespace

DbServer::DbServer(int argc, char* argv[])
    : ServerApp(argc, argv)
{
}

int DbServer::OnServerInit()
{
    LOG_INFO("DbServer::OnServerInit");

    // ---- HTTP 地址端口（config.yml service_types[APP_DB].http + 实例号）----
    std::pair<std::string, std::string> endpoint;
    std::string                         cfg_err;
    if (!AppTypeMgr::Instance()->TryGetServerIpPort(
            APP_DB,
            gb::config::EndpointKind::Http,
            endpoint, cfg_err))
    {
        LOG_ERROR("DbServer: {}", cfg_err);
        return -1;
    }
    const std::string& http_ip = endpoint.first;
    uint16_t http_port = 0;
    if (!strutil::parse_port(endpoint.second, http_port))
    {
        LOG_ERROR("DbServer: invalid http port \"{}\"", endpoint.second);
        return -1;
    }

    // ---- 共享 IO 池固定 worker：HTTP/PG/Redis 同线程，res->send() 无 strand 保护 ----
    gb::IoService& io_service = server_->GetIoServicePool()->GetIoService().second;
    http_server_.external_io_context = &io_service;
    http_server_.io_context_selector = [&io_service]() -> gb::IoService& {
        return io_service;
    };

    // ---- 中间件配置（解析 + 字段校验）----
    gb::DbConfig db_cfg;
    if (!LoadDbConfig(db_cfg, cfg_err))
    {
        LOG_ERROR("DbServer: invalid pgsql config: {}", cfg_err);
        return -1;
    }
    RedisConfig redis_cfg;
    if (!LoadRedisConfig(redis_cfg, cfg_err))
    {
        LOG_ERROR("DbServer: invalid redis config: {}", cfg_err);
        return -1;
    }
    if (!LoadSessionConfig(session_ttl_sec_, cfg_err))
    {
        LOG_ERROR("DbServer: invalid session config: {}", cfg_err);
        return -1;
    }

    // 注册时写入 Redis 的默认网关地址（gateway 节点 ip:port）
    {
        endpoint = {"", ""};
        if (!AppTypeMgr::Instance()->TryGetServerIpPort(
                APP_GATEWAY,
            gb::config::EndpointKind::Tcp,
                endpoint, cfg_err))
        {
            LOG_ERROR("DbServer: {}", cfg_err);
            return -1;
        }
        default_gateway_ = endpoint.first + ":" + endpoint.second;
    }

    // ---- 创建中间件（与 HTTP 同一 io_context）----
    auth_db_ = std::make_shared<gb::PgConnection>(io_service);
    auth_db_->SetAutoReconnect(true);
    redis_pool_ = std::make_unique<RedisConnectionPool>(io_service);

    // Redis 连接池改为异步建连，避免外部依赖不可达时阻塞 HTTP 启动
    redis_pool_->InitAsync(redis_cfg);
    LOG_INFO("DbServer: redis pool async init started, host={}:{}", redis_cfg.host, redis_cfg.port);

    // PG 异步连接，连接成功后幂等建表
    auth_db_->AsyncConnect(db_cfg, [this, db_cfg](bool ok) {
        if (ok)
        {
            LOG_INFO("DbServer: postgres connected ({}:{}/{})",
                     db_cfg.host, db_cfg.port, db_cfg.database);
            auth_db_->AsyncExecute(
                "CREATE TABLE IF NOT EXISTS users ("
                "username TEXT PRIMARY KEY, "
                "password TEXT NOT NULL, "
                "created_at TIMESTAMPTZ NOT NULL DEFAULT now())",
                [](uint64_t) {});
        }
        else
        {
            LOG_ERROR("DbServer: postgres connect failed ({}:{}/{})",
                      db_cfg.host, db_cfg.port, db_cfg.database);
        }
    });

    // ---- HTTP 路由 ----
    http_server_.config.address = http_ip;
    http_server_.config.port = http_port;

    http_server_.resource["^/api/login$"]["POST"] = [this](
        std::shared_ptr<HttpServer::Response> res,
        std::shared_ptr<HttpServer::Request> req)
    {
        const std::string ip = req->remote_endpoint_address();
        LOG_INFO("DbServer: http request POST /api/login from {}", ip);
        LoginBody         body;
        if (!ParseJsonBody(req, body))
        {
            SendJson(res, gb::http::StatusCode::client_error_bad_request,
                     ApiResponse{1, "invalid request"});
            return;
        }
        // 仅做长度防护（不套用注册密码强度规则，兼容历史账号）；统一返回 invalid credentials
        if (body.username.empty() || body.password.empty() ||
            body.username.size() > kMaxLoginUsernameLen ||
            body.password.size() > gb::security::kPasswordMaxLen)
        {
            gb::metrics::Registry::Instance().Inc("gb_auth_login_failed_total");
            SendJson(res, gb::http::StatusCode::client_error_unauthorized,
                     ApiResponse{1, "invalid credentials"});
            return;
        }
        // 限流：IP + 用户名两个维度，超限返回 429
        const int64_t now = NowMs();
        if (!rate_limiter_.Allow("login:ip:" + ip, now, kLoginPerIpPerMin, kRateWindowMs) ||
            !rate_limiter_.Allow("login:user:" + body.username, now, kLoginPerUserPerMin, kRateWindowMs))
        {
            gb::metrics::Registry::Instance().Inc("gb_auth_rate_limited_total");
            SendJson(res, gb::http::StatusCode::client_error_too_many_requests,
                     ApiResponse{1, "too many requests"});
            return;
        }
        HandleLogin(std::move(res), std::move(body.username), std::move(body.password));
    };

    http_server_.resource["^/api/register$"]["POST"] = [this](
        std::shared_ptr<HttpServer::Response> res,
        std::shared_ptr<HttpServer::Request> req)
    {
        const std::string ip = req->remote_endpoint_address();
        LOG_INFO("DbServer: http request POST /api/register from {}", ip);
        if (!rate_limiter_.Allow("register:ip:" + ip, NowMs(), kRegisterPerIpPerMin, kRateWindowMs))
        {
            gb::metrics::Registry::Instance().Inc("gb_auth_rate_limited_total");
            SendJson(res, gb::http::StatusCode::client_error_too_many_requests,
                     ApiResponse{1, "too many requests"});
            return;
        }
        LoginBody body;
        if (!ParseJsonBody(req, body))
        {
            SendJson(res, gb::http::StatusCode::client_error_bad_request,
                     ApiResponse{1, "invalid request"});
            return;
        }
        std::string err;
        if (!gb::security::ValidateUsername(body.username, err) ||
            !gb::security::ValidatePassword(body.password, err))
        {
            SendJson(res, gb::http::StatusCode::client_error_bad_request, ApiResponse{1, err});
            return;
        }
        HandleRegister(std::move(res), std::move(body.username), std::move(body.password));
    };

    // 会话校验：网关/登录服可用它校验客户端携带的 token（含顶号与过期检查）
    http_server_.resource["^/api/session/verify$"]["POST"] = [this](
        std::shared_ptr<HttpServer::Response> res,
        std::shared_ptr<HttpServer::Request> req)
    {
        TokenBody body;
        if (!ParseJsonBody(req, body) || body.token.empty())
        {
            SendJson(res, gb::http::StatusCode::client_error_bad_request,
                     ApiResponse{1, "invalid request"});
            return;
        }
        LOG_INFO("DbServer: http request POST /api/session/verify from {}",
                 req->remote_endpoint_address());
        if (!gb::security::IsWellFormedSessionToken(body.token))
        {
            SendJson(res, gb::http::StatusCode::client_error_unauthorized,
                     ApiResponse{1, "invalid session"});
            return;
        }
        HandleSessionVerify(std::move(res), std::move(body.token));
    };

    // 登出：删除会话（幂等，重复登出/无效 token 也返回 ok）
    http_server_.resource["^/api/logout$"]["POST"] = [this](
        std::shared_ptr<HttpServer::Response> res,
        std::shared_ptr<HttpServer::Request> req)
    {
        TokenBody body;
        if (!ParseJsonBody(req, body))
        {
            SendJson(res, gb::http::StatusCode::client_error_bad_request,
                     ApiResponse{1, "invalid request"});
            return;
        }
        LOG_INFO("DbServer: http request POST /api/logout from {}",
                 req->remote_endpoint_address());
        HandleLogout(std::move(res), std::move(body.token));
    };

    try
    {
        http_server_.bind();
        http_server_.accept_and_run();
    }
    catch (const std::exception& e)
    {
        LOG_ERROR("DbServer failed to start HTTP server on {}:{}: {}", http_ip, http_port, e.what());
        http_server_.stop();
        return -1;
    }

    LOG_INFO("DbServer HTTP listening on {}:{}", http_ip, http_port);
    return 0;
}

void DbServer::OnStopNetwork()
{
    // 在 IO 线程排干前先关闭 HTTP 与中间件（它们与 TCP 服务器共用 IO 池）
    http_server_.stop();
    if (redis_pool_)
        redis_pool_->CloseAll();
    if (auth_db_)
        auth_db_->AsyncClose([]() {});
    ServerApp::OnStopNetwork();
}

int DbServer::OnCleanup()
{
    http_server_.stop();
    if (auth_db_)
    {
        auth_db_->AsyncClose([]() {});
    }
    if (redis_pool_)
    {
        redis_pool_->CloseAll();
    }
    return ServerApp::OnCleanup();
}

void DbServer::HandleRegister(const std::shared_ptr<HttpServer::Response>& res,
                              std::string username, std::string password)
{
    // 1) 检查用户名是否已存在
    std::vector<gb::DbValue> check_params{gb::DbValue(username)};
    auth_db_->AsyncQuery("SELECT 1 FROM users WHERE username=$1", check_params,
        [this, res, username, password](gb::DbResult result) {
            if (!result.is_ok())
            {
                LOG_ERROR("DbServer: register check failed: {}", result.error().message);
                SendJson(res, gb::http::StatusCode::server_error_internal_server_error,
                         ApiResponse{1, "internal error"});
                return;
            }
            if (result.rows_count() > 0)
            {
                SendJson(res, gb::http::StatusCode::client_error_conflict,
                         ApiResponse{1, "username already exists"});
                return;
            }

            // 2) 计算 Argon2id 哈希（约 20ms，与 HTTP 同线程；已由 IP 限流保护）
            const std::string hash = gb::security::PasswordHasher::Hash(password);
            if (hash.empty())
            {
                LOG_ERROR("DbServer: password hash failed");
                SendJson(res, gb::http::StatusCode::server_error_internal_server_error,
                         ApiResponse{1, "internal error"});
                return;
            }

            // 3) 插入用户（密码存 Argon2id PHC 串；参数化执行，防 SQL 注入）
            std::vector<gb::DbValue> insert_params{gb::DbValue(username), gb::DbValue(hash)};
            auth_db_->AsyncQuery(
                "INSERT INTO users(username, password) VALUES($1, $2)", insert_params,
                [this, res, username](gb::DbResult result) {
                    if (!result.is_ok() || result.affected_rows() == 0)
                    {
                        LOG_ERROR("DbServer: insert user failed: {}",
                                  result.is_ok() ? username : result.error().message);
                        SendJson(res, gb::http::StatusCode::server_error_internal_server_error,
                                 ApiResponse{1, "internal error"});
                        return;
                    }
                    gb::metrics::Registry::Instance().Inc("gb_auth_register_total");

                    // 4) 写入默认网关地址
                    auto* conn = redis_pool_->GetConnection();
                    if (conn == nullptr)
                    {
                        LOG_ERROR("DbServer: redis connection unavailable");
                        SendJson(res, gb::http::StatusCode::server_error_internal_server_error,
                                 ApiResponse{1, "internal error"});
                        return;
                    }
                    conn->AsyncSet("gateway:" + username, default_gateway_,
                        [res](RedisError err) {
                            if (err)
                            {
                                LOG_ERROR("DbServer: write gateway failed: {}", err.message);
                                SendJson(res, gb::http::StatusCode::server_error_internal_server_error,
                                         ApiResponse{1, "internal error"});
                                return;
                            }
                            SendJson(res, gb::http::StatusCode::success_ok,
                                     ApiResponse{0, "registered"});
                        });
                });
        });
}

void DbServer::HandleLogin(const std::shared_ptr<HttpServer::Response>& res,
                           std::string username, std::string password)
{
    // 1) PG 校验用户名/密码
    std::vector<gb::DbValue> params{gb::DbValue(username)};
    auth_db_->AsyncQuery("SELECT password FROM users WHERE username=$1", params,
        [this, res, username, password](gb::DbResult result) {
            if (!result.is_ok())
            {
                LOG_ERROR("DbServer: login query failed: {}", result.error().message);
                SendJson(res, gb::http::StatusCode::server_error_internal_server_error,
                         ApiResponse{1, "internal error"});
                return;
            }
            if (result.rows_count() == 0)
            {
                // 未知用户也执行一次校验，使失败耗时与存在用户一致，降低按耗时枚举用户名风险
                gb::security::PasswordHasher::Verify(
                    password, gb::security::PasswordHasher::DummyHash());
                gb::metrics::Registry::Instance().Inc("gb_auth_login_failed_total");
                SendJson(res, gb::http::StatusCode::client_error_unauthorized,
                         ApiResponse{1, "invalid credentials"});
                return;
            }
            gb::DbRow    row = result.next();
            std::string  stored(row["password"].as_string());
            const auto   vr = gb::security::PasswordHasher::Verify(password, stored);
            if (vr == gb::security::PasswordVerifyResult::Failed)
            {
                gb::metrics::Registry::Instance().Inc("gb_auth_login_failed_total");
                SendJson(res, gb::http::StatusCode::client_error_unauthorized,
                         ApiResponse{1, "invalid credentials"});
                return;
            }
            if (vr == gb::security::PasswordVerifyResult::OkNeedsRehash)
            {
                // 旧 MD5 / 旧参数哈希：登录成功后渐进升级为 Argon2id（失败不影响本次登录）
                const std::string new_hash = gb::security::PasswordHasher::Hash(password);
                if (!new_hash.empty())
                {
                    std::vector<gb::DbValue> up_params{gb::DbValue(new_hash), gb::DbValue(username)};
                    auth_db_->AsyncQuery("UPDATE users SET password=$1 WHERE username=$2", up_params,
                        [username](gb::DbResult r) {
                            if (!r.is_ok())
                            {
                                LOG_ERROR("DbServer: upgrade password hash failed for {}: {}",
                                          username, r.error().message);
                            }
                            else
                            {
                                LOG_INFO("DbServer: upgraded password hash to argon2id for {}",
                                         username);
                            }
                        });
                }
            }

            // 2) 取网关地址并签发会话 token
            IssueSession(res, username);
        });
}

void DbServer::IssueSession(const std::shared_ptr<HttpServer::Response>& res, std::string username)
{
    auto* conn = redis_pool_->GetConnection();
    if (conn == nullptr)
    {
        LOG_ERROR("DbServer: redis connection unavailable");
        SendJson(res, gb::http::StatusCode::server_error_internal_server_error,
                 ApiResponse{1, "internal error"});
        return;
    }
    conn->AsyncGet("gateway:" + username,
        [this, res, username](RedisError err, std::string gateway) {
            if (err || gateway.empty())
            {
                SendJson(res, gb::http::StatusCode::client_error_not_found,
                         ApiResponse{1, "gateway not found"});
                return;
            }
            const std::string token = gb::security::GenerateSessionToken();
            const std::string token_hash = gb::security::HashSessionToken(token);
            if (token.empty() || token_hash.empty())
            {
                LOG_ERROR("DbServer: generate session token failed");
                SendJson(res, gb::http::StatusCode::server_error_internal_server_error,
                         ApiResponse{1, "internal error"});
                return;
            }
            auto* conn = redis_pool_->GetConnection();
            if (conn == nullptr)
            {
                LOG_ERROR("DbServer: redis connection unavailable");
                SendJson(res, gb::http::StatusCode::server_error_internal_server_error,
                         ApiResponse{1, "internal error"});
                return;
            }
            const int64_t ttl = session_ttl_sec_;
            // Redis 只存 token 哈希：session:<hash> -> username
            conn->AsyncSetEx("session:" + token_hash, username, ttl,
                [this, res, username, token, token_hash, gateway, ttl](RedisError err) {
                    if (err)
                    {
                        LOG_ERROR("DbServer: store session failed: {}", err.message);
                        SendJson(res, gb::http::StatusCode::server_error_internal_server_error,
                                 ApiResponse{1, "internal error"});
                        return;
                    }
                    auto* conn = redis_pool_->GetConnection();
                    if (conn == nullptr)
                    {
                        LOG_ERROR("DbServer: redis connection unavailable");
                        SendJson(res, gb::http::StatusCode::server_error_internal_server_error,
                                 ApiResponse{1, "internal error"});
                        return;
                    }
                    // 顶号：覆盖 session_user:<username>，旧 token 在 verify 时不再匹配
                    conn->AsyncSetEx("session_user:" + username, token_hash, ttl,
                        [res, token, gateway, ttl](RedisError err) {
                            if (err)
                            {
                                LOG_ERROR("DbServer: store active session failed: {}", err.message);
                                SendJson(res, gb::http::StatusCode::server_error_internal_server_error,
                                         ApiResponse{1, "internal error"});
                                return;
                            }
                            gb::metrics::Registry::Instance().Inc("gb_auth_login_success_total");
                            gb::metrics::Registry::Instance().Inc("gb_auth_session_issued_total");
                            SendJson(res, gb::http::StatusCode::success_ok,
                                     DataResponse<LoginData>{0, "ok", LoginData{gateway, token, ttl}});
                        });
                });
        });
}

void DbServer::HandleSessionVerify(const std::shared_ptr<HttpServer::Response>& res, std::string token)
{
    auto* conn = redis_pool_->GetConnection();
    if (conn == nullptr)
    {
        LOG_ERROR("DbServer: redis connection unavailable");
        SendJson(res, gb::http::StatusCode::server_error_internal_server_error,
                 ApiResponse{1, "internal error"});
        return;
    }
    const std::string token_hash = gb::security::HashSessionToken(token);
    conn->AsyncGet("session:" + token_hash,
        [this, res, token_hash](RedisError err, std::string username) {
            if (err)
            {
                LOG_ERROR("DbServer: session lookup failed: {}", err.message);
                SendJson(res, gb::http::StatusCode::server_error_internal_server_error,
                         ApiResponse{1, "internal error"});
                return;
            }
            if (username.empty())
            {
                SendJson(res, gb::http::StatusCode::client_error_unauthorized,
                         ApiResponse{1, "invalid session"});
                return;
            }
            auto* conn = redis_pool_->GetConnection();
            if (conn == nullptr)
            {
                LOG_ERROR("DbServer: redis connection unavailable");
                SendJson(res, gb::http::StatusCode::server_error_internal_server_error,
                         ApiResponse{1, "internal error"});
                return;
            }
            conn->AsyncGet("session_user:" + username,
                [this, res, username, token_hash](RedisError err, std::string active_hash) {
                    if (err)
                    {
                        LOG_ERROR("DbServer: active session lookup failed: {}", err.message);
                        SendJson(res, gb::http::StatusCode::server_error_internal_server_error,
                                 ApiResponse{1, "internal error"});
                        return;
                    }
                    // 顶号 / 登出 / 过期：只有当前有效会话哈希匹配才通过
                    if (active_hash.empty() ||
                        !gb::security::ConstantTimeEquals(active_hash, token_hash))
                    {
                        SendJson(res, gb::http::StatusCode::client_error_unauthorized,
                                 ApiResponse{1, "invalid session"});
                        return;
                    }
                    auto* conn = redis_pool_->GetConnection();
                    if (conn == nullptr)
                    {
                        LOG_ERROR("DbServer: redis connection unavailable");
                        SendJson(res, gb::http::StatusCode::server_error_internal_server_error,
                                 ApiResponse{1, "internal error"});
                        return;
                    }
                    conn->AsyncGet("gateway:" + username,
                        [res, username](RedisError err, std::string gateway) {
                            if (err)
                            {
                                LOG_ERROR("DbServer: gateway lookup failed: {}", err.message);
                                SendJson(res, gb::http::StatusCode::server_error_internal_server_error,
                                         ApiResponse{1, "internal error"});
                                return;
                            }
                            SendJson(res, gb::http::StatusCode::success_ok,
                                     DataResponse<SessionData>{0, "ok", SessionData{username, gateway}});
                        });
                });
        });
}

void DbServer::HandleLogout(const std::shared_ptr<HttpServer::Response>& res, std::string token)
{
    if (!gb::security::IsWellFormedSessionToken(token))
    {
        // 格式非法视为无效会话：幂等返回 ok
        SendJson(res, gb::http::StatusCode::success_ok, ApiResponse{0, "ok"});
        return;
    }
    auto* conn = redis_pool_->GetConnection();
    if (conn == nullptr)
    {
        LOG_ERROR("DbServer: redis connection unavailable");
        SendJson(res, gb::http::StatusCode::server_error_internal_server_error,
                 ApiResponse{1, "internal error"});
        return;
    }
    const std::string token_hash = gb::security::HashSessionToken(token);
    conn->AsyncGet("session:" + token_hash,
        [this, res, token_hash](RedisError err, std::string username) {
            if (err)
            {
                LOG_ERROR("DbServer: logout lookup failed: {}", err.message);
                SendJson(res, gb::http::StatusCode::server_error_internal_server_error,
                         ApiResponse{1, "internal error"});
                return;
            }
            if (username.empty())
            {
                SendJson(res, gb::http::StatusCode::success_ok, ApiResponse{0, "ok"});
                return;
            }
            auto* conn = redis_pool_->GetConnection();
            if (conn == nullptr)
            {
                LOG_ERROR("DbServer: redis connection unavailable");
                SendJson(res, gb::http::StatusCode::server_error_internal_server_error,
                         ApiResponse{1, "internal error"});
                return;
            }
            conn->AsyncDel("session:" + token_hash,
                [this, res, username, token_hash](RedisError err, int64_t) {
                    if (err)
                    {
                        LOG_ERROR("DbServer: logout delete session failed: {}", err.message);
                        SendJson(res, gb::http::StatusCode::server_error_internal_server_error,
                                 ApiResponse{1, "internal error"});
                        return;
                    }
                    auto* conn = redis_pool_->GetConnection();
                    if (conn == nullptr)
                    {
                        LOG_ERROR("DbServer: redis connection unavailable");
                        SendJson(res, gb::http::StatusCode::server_error_internal_server_error,
                                 ApiResponse{1, "internal error"});
                        return;
                    }
                    conn->AsyncGet("session_user:" + username,
                        [this, res, username, token_hash](RedisError err, std::string active_hash) {
                            if (err)
                            {
                                LOG_ERROR("DbServer: logout active session lookup failed: {}",
                                          err.message);
                                SendJson(res, gb::http::StatusCode::server_error_internal_server_error,
                                         ApiResponse{1, "internal error"});
                                return;
                            }
                            // 仅当登出的正是当前有效会话时才清除 session_user
                            if (active_hash.empty() ||
                                !gb::security::ConstantTimeEquals(active_hash, token_hash))
                            {
                                SendJson(res, gb::http::StatusCode::success_ok,
                                         ApiResponse{0, "ok"});
                                return;
                            }
                            auto* conn = redis_pool_->GetConnection();
                            if (conn == nullptr)
                            {
                                LOG_ERROR("DbServer: redis connection unavailable");
                                SendJson(res,
                                         gb::http::StatusCode::server_error_internal_server_error,
                                         ApiResponse{1, "internal error"});
                                return;
                            }
                            conn->AsyncDel("session_user:" + username,
                                [res](RedisError err, int64_t) {
                                    if (err)
                                    {
                                        LOG_ERROR("DbServer: logout delete active session failed: {}",
                                                  err.message);
                                        SendJson(res,
                                                 gb::http::StatusCode::server_error_internal_server_error,
                                                 ApiResponse{1, "internal error"});
                                        return;
                                    }
                                    SendJson(res, gb::http::StatusCode::success_ok,
                                             ApiResponse{0, "ok"});
                                });
                        });
                });
        });
}
