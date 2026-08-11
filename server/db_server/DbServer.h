#pragma once
#include "app/server_app.h"
#include "network/http/server_http.hpp"
#include "middleware/redis/redis_pool.h"
#include "middleware/postgres/pg_connection.h"
#include <memory>
#include <string>

/// DB 服务器：对外提供 HTTP 注册/登录接口。
///
/// 架构（见 server/db_server/CMakeLists.txt）：
///   db_server      → HTTP 注册/登录 → PostgreSQL(凭证) + Redis(网关地址)
///   login_server   → 查询 db_server → 验证登录 → 返回 gateway 地址
///   gateway_server → 转发消息到 scene_server
///
/// 客户端流程：
///   1. POST /api/register → 创建用户（PG 存密码哈希 + Redis 写默认网关）
///   2. POST /api/login    → 校验密码（PG）+ 返回网关地址（Redis）
///   3. 客户端连接 gateway_server 进入游戏
class DbServer : public ServerApp
{
public:
    using HttpServer = gb::http::Server<gb::http::HTTP>;

    DbServer(int argc, char* argv[]);
    ~DbServer() override = default;

protected:
    int OnServerInit() override;
    int OnCleanup() override;

private:
    // HTTP 处理器入口。异步流程：PG/Redis 回调在 io_context 线程执行，
    // 与 HTTP 连接处理同一线程，可安全调用 res->send()。
    void HandleLogin(const std::shared_ptr<HttpServer::Response>& res,
                     std::string username, std::string password);
    void HandleRegister(const std::shared_ptr<HttpServer::Response>& res,
                        std::string username, std::string password);

    /// 从请求体解析账号密码：优先 JSON body，兜底 query_string。
    static std::pair<std::string, std::string> ParseCredentials(
        const std::shared_ptr<HttpServer::Request>& req);

    /// 以 JSON 内容类型回写响应并发送。
    static void SendJson(const std::shared_ptr<HttpServer::Response>& res,
                         gb::http::StatusCode status, const std::string& json);

private:
    HttpServer http_server_;
    /// 登录凭证库（PG）。shared_ptr：PgConnection 内部基于 enable_shared_from_this。
    std::shared_ptr<gb::PgConnection> auth_db_;
    /// Redis 网关地址池（unique_ptr：构造需要 io_context 引用，OnServerInit 创建）。
    std::unique_ptr<RedisConnectionPool> redis_pool_;
    /// 注册时写入 Redis 的默认网关地址（ip:port）。
    std::string default_gateway_;
};
