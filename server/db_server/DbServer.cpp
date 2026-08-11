#include "DbServer.h"
#include "app/types.h"
#include "misc/res_path.h"
#include "misc/md5.hpp"
#include "network/http/status_code.hpp"
#include <glaze/glaze.hpp>
#include <pugixml.hpp>
#include <cstdint>
#include <utility>

/// POST /api/login 与 /api/register 的 JSON 请求体。
/// glaze 反射要求外部链接，故定义在全局命名空间。
struct LoginBody
{
    std::string username;
    std::string password;
};

namespace
{

/// 密码哈希。MD5 仅作示例，生产环境请替换为 bcrypt/argon2。
std::string HashPassword(const std::string& password)
{
    return std::to_string(MD5::MD5Hash64(password.c_str()));
}

/// 从 server_config.xml <pgsql> 节点加载 PG 配置。
gb::DbConfig LoadDbConfig()
{
    gb::DbConfig cfg;
    pugi::xml_document doc;
    if (doc.load_file(ResPath::Instance()->FindResPath("config/server_config.xml").c_str()))
    {
        pugi::xml_node node = doc.document_element().child("pgsql");
        if (node)
        {
            if (auto n = node.child("host")) cfg.host = n.text().get();
            if (auto n = node.child("port")) cfg.port = static_cast<uint16_t>(n.text().as_uint());
            if (auto n = node.child("user")) cfg.user = n.text().get();
            if (auto n = node.child("password")) cfg.password = n.text().get();
            if (auto n = node.child("database")) cfg.database = n.text().get();
            if (auto n = node.child("use_ssl")) cfg.use_ssl = n.text().as_bool();
            if (auto n = node.child("connect_timeout")) cfg.connect_timeout_sec = n.text().as_int();
        }
    }
    return cfg;
}

/// 从 server_config.xml <redis> 节点加载 Redis 配置。
RedisConfig LoadRedisConfig()
{
    RedisConfig cfg;
    pugi::xml_document doc;
    if (doc.load_file(ResPath::Instance()->FindResPath("config/server_config.xml").c_str()))
    {
        pugi::xml_node node = doc.document_element().child("redis");
        if (node)
        {
            if (auto n = node.child("host")) cfg.host = n.text().get();
            if (auto n = node.child("port")) cfg.port = static_cast<uint16_t>(n.text().as_uint());
            if (auto n = node.child("password")) cfg.password = n.text().get();
            if (auto n = node.child("db")) cfg.db_index = n.text().as_int();
            if (auto n = node.child("pool_size")) cfg.pool_size = n.text().as_int();
            if (auto n = node.child("timeout")) cfg.timeout_ms = n.text().as_int();
        }
    }
    return cfg;
}

} // namespace

DbServer::DbServer(int argc, char* argv[])
    : ServerApp(argc, argv)
{
}

int DbServer::OnServerInit()
{
    LOG_INFO("DbServer::OnServerInit");

    // ---- HTTP 地址端口（server_config.xml <dbmgr> 节点）----
    auto [http_ip, http_port_str] = AppTypeMgr::Instance()->GetServerIpPort(
        APP_DB_MGR,
#ifdef WIN32
        UIR_TYPE::UT_WIN_HTTP
#else
        UIR_TYPE::UT_LINUX_HTTP
#endif
    );
    if (http_ip.empty() || http_port_str.empty())
    {
        LOG_ERROR("DbServer: missing <dbmgr> http config in server_config.xml");
        return -1;
    }
    uint16_t http_port = static_cast<uint16_t>(std::stoul(http_port_str));

    // ---- 共享 IO 池固定 worker：HTTP/PG/Redis 同线程，res->send() 无 strand 保护 ----
    gb::IoService& io_service = server_->GetIoServicePool()->GetIoService().second;
    http_server_.external_io_context = &io_service;
    http_server_.io_context_selector = [&io_service]() -> gb::IoService& {
        return io_service;
    };

    // ---- 中间件配置 ----
    gb::DbConfig db_cfg = LoadDbConfig();
    RedisConfig redis_cfg = LoadRedisConfig();

    // 注册时写入 Redis 的默认网关地址（gateway 节点 ip:port）
    {
        auto [gw_ip, gw_port] = AppTypeMgr::Instance()->GetServerIpPort(
            APP_GATEWAY,
#ifdef WIN32
            UIR_TYPE::UT_WIN_TCP
#else
            UIR_TYPE::UT_LINUX_TCP
#endif
        );
        default_gateway_ = gw_ip + ":" + gw_port;
    }

    // ---- 创建中间件（与 HTTP 同一 io_context）----
    auth_db_ = std::make_shared<gb::PgConnection>(io_service);
    redis_pool_ = std::make_unique<RedisConnectionPool>(io_service);

    // Redis 连接池：同步阻塞建连（主线程调用，可接受）
    if (!redis_pool_->Init(redis_cfg))
    {
        LOG_WARN("DbServer: redis pool init partially failed, host={}:{}",
                 redis_cfg.host, redis_cfg.port);
    }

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
        auto [username, password] = ParseCredentials(req);
        if (username.empty() || password.empty())
        {
            SendJson(res, gb::http::StatusCode::client_error_bad_request,
                     R"({"code":1,"msg":"username or password required"})");
            return;
        }
        HandleLogin(std::move(res), std::move(username), std::move(password));
    };

    http_server_.resource["^/api/register$"]["POST"] = [this](
        std::shared_ptr<HttpServer::Response> res,
        std::shared_ptr<HttpServer::Request> req)
    {
        auto [username, password] = ParseCredentials(req);
        if (username.empty() || password.empty())
        {
            SendJson(res, gb::http::StatusCode::client_error_bad_request,
                     R"({"code":1,"msg":"username or password required"})");
            return;
        }
        HandleRegister(std::move(res), std::move(username), std::move(password));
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
                         R"({"code":1,"msg":"internal error"})");
                return;
            }
            if (result.rows_count() > 0)
            {
                SendJson(res, gb::http::StatusCode::client_error_conflict,
                         R"({"code":1,"msg":"username already exists"})");
                return;
            }

            // 2) 插入用户（密码存哈希；参数化执行，防 SQL 注入）
            std::vector<gb::DbValue> insert_params{
                gb::DbValue(username), gb::DbValue(HashPassword(password))};
            auth_db_->AsyncQuery(
                "INSERT INTO users(username, password) VALUES($1, $2)", insert_params,
                [this, res, username](gb::DbResult result) {
                    if (!result.is_ok() || result.affected_rows() == 0)
                    {
                        LOG_ERROR("DbServer: insert user failed: {}",
                                  result.is_ok() ? username : result.error().message);
                        SendJson(res, gb::http::StatusCode::server_error_internal_server_error,
                                 R"({"code":1,"msg":"internal error"})");
                        return;
                    }

                    // 3) 写入默认网关地址
                    auto* conn = redis_pool_->GetConnection();
                    if (conn == nullptr)
                    {
                        LOG_ERROR("DbServer: redis connection unavailable");
                        SendJson(res, gb::http::StatusCode::server_error_internal_server_error,
                                 R"({"code":1,"msg":"internal error"})");
                        return;
                    }
                    conn->AsyncSet("gateway:" + username, default_gateway_,
                        [res](RedisError err) {
                            if (err)
                            {
                                LOG_ERROR("DbServer: write gateway failed: {}", err.message);
                                SendJson(res, gb::http::StatusCode::server_error_internal_server_error,
                                         R"({"code":1,"msg":"internal error"})");
                                return;
                            }
                            SendJson(res, gb::http::StatusCode::success_ok,
                                     R"({"code":0,"msg":"registered"})");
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
                         R"({"code":1,"msg":"internal error"})");
                return;
            }
            if (result.rows_count() == 0)
            {
                SendJson(res, gb::http::StatusCode::client_error_unauthorized,
                         R"({"code":1,"msg":"invalid credentials"})");
                return;
            }
            gb::DbRow row = result.next();
            std::string stored(row["password"].as_string());
            if (stored != HashPassword(password))
            {
                SendJson(res, gb::http::StatusCode::client_error_unauthorized,
                         R"({"code":1,"msg":"invalid credentials"})");
                return;
            }

            // 2) Redis 取网关地址
            auto* conn = redis_pool_->GetConnection();
            if (conn == nullptr)
            {
                LOG_ERROR("DbServer: redis connection unavailable");
                SendJson(res, gb::http::StatusCode::server_error_internal_server_error,
                         R"({"code":1,"msg":"internal error"})");
                return;
            }
            conn->AsyncGet("gateway:" + username,
                [res](RedisError err, std::string gateway) {
                    if (err || gateway.empty())
                    {
                        SendJson(res, gb::http::StatusCode::client_error_not_found,
                                 R"({"code":1,"msg":"gateway not found"})");
                        return;
                    }
                    SendJson(res, gb::http::StatusCode::success_ok,
                             "{\"code\":0,\"msg\":\"ok\",\"data\":{\"gateway\":\"" +
                                 gateway + "\"}}");
                });
        });
}

std::pair<std::string, std::string> DbServer::ParseCredentials(
    const std::shared_ptr<HttpServer::Request>& req)
{
    // 优先 JSON body: {"username": "...", "password": "..."}
    const std::string body = req->content.string();
    if (!body.empty() && body.front() == '{')
    {
        auto parsed = glz::read_json<LoginBody>(body);
        if (parsed)
        {
            return {std::move(parsed->username), std::move(parsed->password)};
        }
    }

    // 兜底 query_string: ?username=xxx&password=xxx
    auto query = req->parse_query_string();
    std::string username;
    std::string password;
    for (auto& [key, value] : query)
    {
        if (key == "username") username = value;
        if (key == "password") password = value;
    }
    return {std::move(username), std::move(password)};
}

void DbServer::SendJson(const std::shared_ptr<HttpServer::Response>& res,
                        gb::http::StatusCode status, const std::string& json)
{
    res->write(status, json, {{"Content-Type", "application/json"}});
    res->send();
}
