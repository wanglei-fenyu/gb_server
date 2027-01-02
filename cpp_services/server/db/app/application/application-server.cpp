module;
#include <exception>
#include <source_location>
#include <glaze/glaze.hpp>
#include <memory>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <utility>

#include <string>
#include <vector>
#include <cstddef>
#include <stdexcept>
#include <asio.hpp>
#include <asio/error.hpp>
module gb.server.db.app;
import gb.assembly;
import gb.base.config;
import gb.base.log;
import gb.base.metrics;
import gb.base.misc;
import gb.base.security;
import gb.contracts;
import gb.middleware.etcd;
import gb.middleware.nats;
import gb.middleware.postgres;
import gb.middleware.redis;
import gb.net.base;
import gb.net.http;
import gb.net.io;
import gb.runtime.app;
import gb.runtime.redis;
import gb.runtime.worker;
import gb.server.db.core;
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
/// database 是维护库（建库用），业务库由 SQL 目录决定；schema 统一取集群名 cluster（GB_CLUSTER）。
bool LoadDbConfig(gb::DbConfig& cfg, std::string& schema, std::string& sql_dir,
                  std::string& err)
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
    int pool = 0;
    if (!loader->GetInt("pgsql.pool_size", pool, 1, 32, err, false))
        return false;
    if (pool > 0)
        cfg.pool_size = static_cast<size_t>(pool);
    // PG schema 统一取集群名（cluster = GB_CLUSTER），Windows / Linux 各用各的 schema；
    // cluster 加载期已校验（^[a-z][a-z0-9_]{0,30}$），天然满足 PG 标识符规则。
    schema = loader->Cluster();
    if (!gb::db::PgCatalog::IsValidIdentifier(schema))
    {
        err = "cluster 非法: \"" + schema +
              "\"（PG schema 需满足 ^[a-z_][a-z0-9_]*$ 且 <=63 字符，如 win_dev/linux_dev）";
        return false;
    }
    sql_dir = text("pgsql.sql_dir");
    if (sql_dir.empty())
        sql_dir = "sql";
    err.clear();
    return true;
}

} // namespace

DbServer::DbServer(int argc, char* argv[])
    : ServerApp(argc, argv)
{
    // 显式装配中间件连接/注册/释放（实现位于 gb_assembly）：
    // ServerApp 本身不再隐式依赖任何 middleware。
    SetAssembly(std::make_unique<gb::assembly::DefaultServerAssembly>());
}

int DbServer::OnServerInit()
{
    gb::log::Info(std::source_location::current(), "DbServer::OnServerInit");

    // ---- HTTP 地址端口（config.yml service_types[APP_DB].http + 实例号）----
    std::pair<std::string, std::string> endpoint;
    std::string                         cfg_err;
    if (!AppTypeMgr::Instance()->TryGetServerIpPort(
            APP_DB,
            gb::config::EndpointKind::Http,
            endpoint, cfg_err))
    {
        gb::log::Error(std::source_location::current(), "DbServer: {}", cfg_err);
        return -1;
    }
    const std::string& http_ip = endpoint.first;
    uint16_t http_port = 0;
    if (!strutil::parse_port(endpoint.second, http_port))
    {
        gb::log::Error(std::source_location::current(), "DbServer: invalid http port \"{}\"", endpoint.second);
        return -1;
    }

    // ---- HTTP 固定使用共享 IO 池的第二个 worker ----
    // 注意：Redis/PG 连接池按轮询分散到共享 IO 池的多个 worker，其回调不一定落在
    // 这个线程上；响应的 write/send 统一由 DbServer::SendJson 投递回本 io_context。
    gb::IoService& io_service = server_->GetIoServicePool()->GetIoService().second;
    http_io_ = &io_service;
    http_server_.external_io_context = &io_service;
    http_server_.io_context_selector = [&io_service]() -> gb::IoService& {
        return io_service;
    };

    // ---- 中间件配置（解析 + 字段校验）----
    gb::DbConfig db_cfg;
    std::string  pg_schema, pg_sql_dir;
    if (!LoadDbConfig(db_cfg, pg_schema, pg_sql_dir, cfg_err))
    {
        gb::log::Error(std::source_location::current(), "DbServer: invalid pgsql config: {}", cfg_err);
        return -1;
    }
    // SQL 目录是业务库与建表脚本的唯一事实源（目录名 = database 名）。
    std::vector<gb::db::SqlDatabase> pg_databases;
    const std::string sql_root = ResPath::Instance()->FindResPath(pg_sql_dir);
    if (!gb::db::PgCatalog::Load(sql_root, pg_databases, cfg_err))
    {
        gb::log::Error(std::source_location::current(), "DbServer: invalid SQL catalog: {}", cfg_err);
        return -1;
    }
    if (!LoadSessionConfig(session_ttl_sec_, cfg_err))
    {
        gb::log::Error(std::source_location::current(), "DbServer: invalid session config: {}", cfg_err);
        return -1;
    }

    // ---- 创建中间件（与 HTTP 同一 io_context）----
    // 一个 PG 实例、多个 database：连接对象构造期就建好，AuthService 等模块可立即持有。
    pg_cluster_ = std::make_shared<gb::db::PgCluster>(
        io_service, db_cfg, pg_schema, pg_databases, db_cfg.database);
    if (!pg_cluster_->Get("user"))
    {
        gb::log::Error(std::source_location::current(), "DbServer: SQL 目录缺少 user 库（AuthService 依赖 users/players 表）: {}",
                  sql_root);
        return -1;
    }
    // Redis：进程级连接池由 assembly 在 OnServicesReady 中统一初始化（所有 C++ 服务共用同一运行时）。
    // db 依赖 Redis 存会话/路由/片归属，未初始化视为启动失败（与原行为一致）。
    redis_pool_ = gb::RedisRuntime::Instance().Pool();
    if (!redis_pool_)
    {
        gb::log::Error(std::source_location::current(), "DbServer: redis unavailable (redis pool not initialized)");
        return -1;
    }

    // ---- 业务模块：账号/会话/花名册走共享 PG/Redis；RouteTable 按分片独立 ----
    runtime_cfg_ = std::make_shared<gb::config::RuntimeConfig>(Runtime());
    picker_      = std::make_shared<gb::PlayerPicker>();
    // 跨服务发现（/<cluster>/services/ 全量主键，组键在 /<cluster>/groups/ 由各服务另行复用）：
    //   - 组权重不再读 config.yml 的 groups：由 DynamicGroupRing 从在线 game 的 -w 汇总
    //   - route.pick 的 game 候选按 etcd 快照实时变化（实例上下线 / 负载）
    //   - HTTP /api/login、/api/session/verify 返回的 gateway 地址同样实时读快照
    // 改实例 / 增减组 / 调整权重都无需重启 db。
    service_directory_ = std::make_shared<gb::ServiceDirectory>(
        gb::ServiceKeyPrefix(gb::config::ClusterName()));
    group_ring_        = std::make_shared<gb::db::DynamicGroupRing>(
        picker_, service_directory_, runtime_cfg_->virtual_nodes);
    gateway_directory_ =
        std::make_shared<gb::db::EtcdGatewayDirectory>(service_directory_, group_ring_);
    auth_service_ = std::make_shared<gb::db::AuthService>(
        pg_cluster_->Get("user"), redis_pool_, gateway_directory_,
        session_ttl_sec_, gb::config::ConfigLoader::Instance()->InstanceId(),
        auth_metrics_);
    gb::db::RouteOptions ropts;
    // Redis 键统一按集群隔离：<cluster>:player_route:<player_id>
    ropts.key_prefix = gb::config::ClusterScoped("player_route:");
    ropts.ttl_sec    = runtime_cfg_->player_route.ttl_sec;
    route_store_ = std::make_shared<gb::db::RouteStore>(redis_pool_, ropts);
    gb::db::SceneStoreOptions sopts;
    // 片归属：<cluster>:slices；玩家场景位置：<cluster>:player_scene:<player_id>
    sopts.slice_hash_key  = gb::SliceDirectory::HashKey(gb::config::ClusterName());
    sopts.presence_prefix = gb::config::ClusterScoped("player_scene:");
    sopts.ttl_sec = runtime_cfg_->player_route.ttl_sec; // 与玩家路由同档长 TTL（默认 7 天兜底）
    scene_store_ = std::make_shared<gb::db::SceneStore>(redis_pool_, sopts);
    const size_t shard_count = WorkerShardCount();
    shards_.Build(shard_count, [&](size_t /*shard*/, size_t /*count*/) {
        auto state   = std::make_shared<gb::db::DbShard>();
        state->table = std::make_shared<gb::db::RouteTable>(gb::config::ConfigLoader::Instance()->InstanceId());
        gb::db::DbNatsHandlers::Deps deps;
        deps.auth    = auth_service_;
        deps.routes  = route_store_;
        deps.table   = state->table;
        deps.ring    = group_ring_;
        deps.runtime = runtime_cfg_;
        deps.games   = service_directory_;
        deps.scenes  = scene_store_;
        state->nats_handlers = std::make_shared<gb::db::DbNatsHandlers>(std::move(deps));
        return state;
    });
    gb::log::Info(std::source_location::current(), "DbServer: {} logic worker shard(s) for NATS handlers", shard_count);

    // 异步启动 PG 集群：维护库查 pg_database 建库（存在就跳过）→ 逐库连库并建
    // <schema> → 按 schema_migrations 顺序执行未跑过的 V<序号>__*.sql。
    // 不阻塞 HTTP 启动；迁移失败记 ERROR 日志与汇总错误，服务仍可起来（与旧行为一致）。
    pg_cluster_->Start([](bool ok, const std::string& cluster_err) {
        if (ok)
            gb::log::Info(std::source_location::current(), "DbServer: pg cluster ready (databases initialized, migrations applied)");
        else
            gb::log::Error(std::source_location::current(), "DbServer: pg cluster init failed: {}", cluster_err);
    });

    // ---- HTTP 路由 ----
    http_server_.config.address = http_ip;
    http_server_.config.port = http_port;
    // 认证接口请求体都很小：给 HTTP 读缓冲设硬上限，防超长请求打满内存
    http_server_.config.max_request_streambuf_size = 64 * 1024;

    http_server_.resource["^/api/login$"]["POST"] = [this](
        std::shared_ptr<HttpServer::Response> res,
        std::shared_ptr<HttpServer::Request> req)
    {
        const std::string ip = req->remote_endpoint_address();
        gb::log::Info(std::source_location::current(), "DbServer: http request POST /api/login from {}", ip);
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
            auth_metrics_.OnLoginFailed();
            SendJson(res, gb::http::StatusCode::client_error_unauthorized,
                     ApiResponse{1, "invalid credentials"});
            return;
        }
        // 限流：IP + 用户名两个维度，超限返回 429
        const int64_t now = NowMs();
        if (!rate_limiter_.Allow("login:ip:" + ip, now, kLoginPerIpPerMin, kRateWindowMs) ||
            !rate_limiter_.Allow("login:user:" + body.username, now, kLoginPerUserPerMin, kRateWindowMs))
        {
            auth_metrics_.OnRateLimited();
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
        gb::log::Info(std::source_location::current(), "DbServer: http request POST /api/register from {}", ip);
        if (!rate_limiter_.Allow("register:ip:" + ip, NowMs(), kRegisterPerIpPerMin, kRateWindowMs))
        {
            auth_metrics_.OnRateLimited();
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
        gb::log::Info(std::source_location::current(), "DbServer: http request POST /api/session/verify from {}",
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
        gb::log::Info(std::source_location::current(), "DbServer: http request POST /api/logout from {}",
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
        gb::log::Error(std::source_location::current(), "DbServer failed to start HTTP server on {}:{}: {}", http_ip, http_port, e.what());
        http_server_.stop();
        return -1;
    }

    gb::log::Info(std::source_location::current(), "DbServer HTTP listening on {}:{}", http_ip, http_port);
    return 0;
}

std::shared_ptr<gb::IWorkerLogic> DbServer::CreateWorkerLogic(size_t shard_index,
                                                              size_t /*shard_count*/)
{
    DbWorkerLogic::Deps deps;
    deps.shards      = &shards_;
    deps.shard_index = shard_index;
    deps.discovery   = &service_directory_;
    return std::make_shared<DbWorkerLogic>(std::move(deps));
}

void DbServer::OnStopNetwork()
{
    // 在 IO 线程排干前先关闭 HTTP 与中间件（它们与 TCP 服务器共用 IO 池）
    http_server_.stop();
    if (pg_cluster_)
        pg_cluster_->AsyncClose();
    ServerApp::OnStopNetwork();
}

int DbServer::OnCleanup()
{
    http_server_.stop();
    if (pg_cluster_)
        pg_cluster_->AsyncClose();
    // 所有 Worker 线程已退出后再取消发现 watch。
    if (service_directory_)
        service_directory_->Stop();
    const int rc = ServerApp::OnCleanup();
    // ServerApp::OnCleanup 会触发 OnRelease：Redis 连接对象在此时销毁并可能同步回调
    // 挂起的命令，进而在 HTTP io_context 已停后登记新的待发响应。此时 IO 线程已 join
    // 且 http_server_ 仍存活，就地写回剩余响应。
    FlushPendingJson();
    return rc;
}

void DbServer::FlushPendingJson()
{
    std::unordered_map<uint64_t, std::shared_ptr<PendingJsonResponse>> pending;
    {
        std::lock_guard<std::mutex> lock(pending_json_mutex_);
        pending.swap(pending_json_);
    }
    if (pending.empty())
        return;
    // 调用时机：Phase 4 OnCleanup / ~DbServer（HTTP IO 线程已 join、http_server_ 仍存活）。
    // 没有并发 IO 线程，直接 write+send 是安全的；send() 置位 sent_，保证 Response
    // 之后在 HTTP Server 销毁后才析构时不会走未发送自动发送路径。
    gb::log::Warn(std::source_location::current(), "DbServer: flushing {} unsent HTTP JSON response(s) at shutdown",
                  pending.size());
    for (auto& kv : pending)
    {
        auto& p = kv.second;
        if (!p || !p->res)
            continue;
        p->res->write(p->status, p->body, {{"Content-Type", "application/json"}});
        p->res->send();
    }
}

void DbServer::HandleRegister(const std::shared_ptr<HttpServer::Response>& res,
                              std::string username, std::string password)
{
    auth_service_->Register(username, password,
        [this, res](const gb::db::RegisterResult& r) {
            gb::http::StatusCode status = gb::http::StatusCode::success_ok;
            switch (r.code)
            {
                case gb::db::AuthCode::Ok:           break;
                case gb::db::AuthCode::InvalidInput: status = gb::http::StatusCode::client_error_bad_request; break;
                case gb::db::AuthCode::UserExists:   status = gb::http::StatusCode::client_error_conflict; break;
                default:                             status = gb::http::StatusCode::server_error_internal_server_error; break;
            }
            SendJson(res, status, ApiResponse{r.code == gb::db::AuthCode::Ok ? 0 : 1, r.message});
        });
}

void DbServer::HandleLogin(const std::shared_ptr<HttpServer::Response>& res,
                           std::string username, std::string password)
{
    auth_service_->Login(username, password,
        [this, res, username](const gb::db::LoginResult& r) {
            if (r.code != gb::db::AuthCode::Ok)
            {
                gb::http::StatusCode status = gb::http::StatusCode::server_error_internal_server_error;
                if (r.code == gb::db::AuthCode::InvalidCredentials)
                    status = gb::http::StatusCode::client_error_unauthorized;
                else if (r.code == gb::db::AuthCode::GatewayNotFound)
                    status = gb::http::StatusCode::server_error_service_unavailable;
                SendJson(res, status, ApiResponse{1, r.message});
                return;
            }
            // 兼容旧的直连 HTTP 登录：该入口不经过 login 选路/game 登录链，
            // 验密成功后立即激活会话（新客户端统一走 Go login 的 NATS 登录链）。
            auth_service_->ActivateSession(username, r.player_id, 0, r.token,
                [this, res, r](const gb::db::ActivateResult& a) {
                    if (a.code != gb::db::AuthCode::Ok)
                    {
                        SendJson(res, gb::http::StatusCode::server_error_internal_server_error,
                                 ApiResponse{1, a.message});
                        return;
                    }
                    SendJson(res, gb::http::StatusCode::success_ok,
                             DataResponse<LoginData>{0, "ok", LoginData{"", r.token, r.expires_in}});
                });
        });
}

void DbServer::HandleSessionVerify(const std::shared_ptr<HttpServer::Response>& res, std::string token)
{
    auto* conn = redis_pool_->GetConnection();
    if (conn == nullptr)
    {
        gb::log::Error(std::source_location::current(), "DbServer: redis connection unavailable");
        SendJson(res, gb::http::StatusCode::server_error_internal_server_error,
                 ApiResponse{1, "internal error"});
        return;
    }
    const std::string token_hash = gb::security::HashSessionToken(token);
    conn->AsyncGet(gb::config::ClusterScoped("session:" + token_hash),
        [this, res, token_hash](RedisError err, std::string username) {
            if (err)
            {
                gb::log::Error(std::source_location::current(), "DbServer: session lookup failed: {}", err.message);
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
                gb::log::Error(std::source_location::current(), "DbServer: redis connection unavailable");
                SendJson(res, gb::http::StatusCode::server_error_internal_server_error,
                         ApiResponse{1, "internal error"});
                return;
            }
            conn->AsyncGet(gb::config::ClusterScoped("session_user:" + username),
                [this, res, username, token_hash](RedisError err, std::string active_hash) {
                    if (err)
                    {
                        gb::log::Error(std::source_location::current(), "DbServer: active session lookup failed: {}", err.message);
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
                        gb::log::Error(std::source_location::current(), "DbServer: redis connection unavailable");
                        SendJson(res, gb::http::StatusCode::server_error_internal_server_error,
                                 ApiResponse{1, "internal error"});
                        return;
                    }
                    conn->AsyncGet(gb::config::ClusterScoped("gateway:" + username),
                        [this, res, username](RedisError err, std::string gateway) {
                            if (err)
                            {
                                gb::log::Error(std::source_location::current(), "DbServer: gateway lookup failed: {}", err.message);
                                SendJson(res, gb::http::StatusCode::server_error_internal_server_error,
                                         ApiResponse{1, "internal error"});
                                return;
                            }
                            // 缓存地址在线就直接返回，无需查库
                            if (!gateway_directory_ ||
                                (!gateway.empty() && gateway_directory_->IsOnline(gateway)))
                            {
                                SendJson(res, gb::http::StatusCode::success_ok,
                                         DataResponse<SessionData>{0, "ok", SessionData{username, gateway}});
                                return;
                            }
                            // 缓存地址已离线 / 缺失：按 username 查真实 player_id 后实时读
                            // etcd 在线快照重选，与登录时的 gateway 选择规则保持一致
                            // （玩家 ID 是注册时分配的雪花值，不能再用 username 哈希代替）。
                            std::shared_ptr<gb::PgConnectionGroup> user_db =
                                pg_cluster_ ? pg_cluster_->Get("user") : nullptr;
                            if (!user_db)
                            {
                                gb::log::Warn(std::source_location::current(), "DbServer: session verify player lookup unavailable");
                                SendJson(res, gb::http::StatusCode::success_ok,
                                         DataResponse<SessionData>{0, "ok", SessionData{username, gateway}});
                                return;
                            }
                            std::vector<gb::DbValue> params{gb::DbValue(username)};
                            user_db->AsyncQuery("SELECT player_id FROM players WHERE username=$1",
                                params,
                                [this, res, username, gateway](gb::DbResult pr) {
                                    std::string chosen = gateway;
                                    if (!pr.is_ok())
                                    {
                                        gb::log::Warn(std::source_location::current(), "DbServer: session verify player lookup failed: {}",
                                                 pr.error().message);
                                    }
                                    else if (pr.rows_count() > 0)
                                    {
                                        gb::DbRow row = pr.next();
                                        const uint64_t player_id =
                                            static_cast<uint64_t>(row["player_id"].as_int64());
                                        if (player_id != 0 && gateway_directory_)
                                            chosen = gateway_directory_->PickForPlayer(player_id);
                                    }
                                    SendJson(res, gb::http::StatusCode::success_ok,
                                             DataResponse<SessionData>{0, "ok",
                                                                       SessionData{username, chosen}});
                                });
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
        gb::log::Error(std::source_location::current(), "DbServer: redis connection unavailable");
        SendJson(res, gb::http::StatusCode::server_error_internal_server_error,
                 ApiResponse{1, "internal error"});
        return;
    }
    const std::string token_hash = gb::security::HashSessionToken(token);
    conn->AsyncGet(gb::config::ClusterScoped("session:" + token_hash),
        [this, res, token_hash](RedisError err, std::string username) {
            if (err)
            {
                gb::log::Error(std::source_location::current(), "DbServer: logout lookup failed: {}", err.message);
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
                gb::log::Error(std::source_location::current(), "DbServer: redis connection unavailable");
                SendJson(res, gb::http::StatusCode::server_error_internal_server_error,
                         ApiResponse{1, "internal error"});
                return;
            }
            conn->AsyncDel(gb::config::ClusterScoped("session:" + token_hash),
                [this, res, username, token_hash](RedisError err, int64_t) {
                    if (err)
                    {
                        gb::log::Error(std::source_location::current(), "DbServer: logout delete session failed: {}", err.message);
                        SendJson(res, gb::http::StatusCode::server_error_internal_server_error,
                                 ApiResponse{1, "internal error"});
                        return;
                    }
                    auto* conn = redis_pool_->GetConnection();
                    if (conn == nullptr)
                    {
                        gb::log::Error(std::source_location::current(), "DbServer: redis connection unavailable");
                        SendJson(res, gb::http::StatusCode::server_error_internal_server_error,
                                 ApiResponse{1, "internal error"});
                        return;
                    }
                    conn->AsyncGet(gb::config::ClusterScoped("session_user:" + username),
                        [this, res, username, token_hash](RedisError err, std::string active_hash) {
                            if (err)
                            {
                                gb::log::Error(std::source_location::current(), "DbServer: logout active session lookup failed: {}",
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
                                gb::log::Error(std::source_location::current(), "DbServer: redis connection unavailable");
                                SendJson(res,
                                         gb::http::StatusCode::server_error_internal_server_error,
                                         ApiResponse{1, "internal error"});
                                return;
                            }
                            conn->AsyncDel(gb::config::ClusterScoped("session_user:" + username),
                                [this, res](RedisError err, int64_t) {
                                    if (err)
                                    {
                                        gb::log::Error(std::source_location::current(), "DbServer: logout delete active session failed: {}",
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

DbServer::~DbServer()
{
    // 兜底：OnCleanup 之后仍可能有延迟登记的响应（例如析构期释放的对象回调）；
    // 在 http_server_ 成员析构前写回，此时 IO 线程已停止。
    FlushPendingJson();
}
