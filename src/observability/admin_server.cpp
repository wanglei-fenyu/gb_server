#include "observability/admin_server.h"

#include "log/log.h"
#include "log/log_config.h"
#include "misc/util_string.h"
#include "network/http/json_response.h"
#include "network/http/server_http.hpp"
#include "observability/metric_help.h"
#include "observability/metrics.h"
#include "script/lua_reload.h"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <map>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

// ── glaze DTO（必须位于全局命名空间并具有外部链接）──────────────────────────

struct AdminHealthBody
{
    std::string status;
};

struct AdminCheckItem
{
    std::string name;
    bool        ok{false};
    std::string detail;
};

struct AdminReadyBody
{
    std::string                 status;
    std::string                 app;
    std::vector<AdminCheckItem> checks;
};

struct AdminVersionBody
{
    std::string app;
    int         app_type{0};
    std::string version;
    std::string build_time;
};

struct AdminLogLevelInput
{
    std::string level;
};

struct AdminLogLevelBody
{
    std::string level;
};

struct AdminLuaReloadInput
{
    bool             dry_run{false};
    std::vector<int> workers{};
};

struct AdminLuaWorkerOutcome
{
    uint32_t    worker{0};
    bool        ok{false};
    std::string error;
};

struct AdminLuaReloadBody
{
    bool                           ok{false};
    bool                           dry_run{false};
    std::string                    from;
    std::string                    to;
    std::string                    error;
    std::vector<AdminLuaWorkerOutcome> workers;
};

struct AdminLuaStatusBody
{
    std::string current;
    std::string last_good;
    bool        watch{false};
    std::string last_action;
    std::string last_result;
    std::string last_time;
};

namespace gb
{

using gb::http::ApiResponse;
using gb::http::SendJson;
using gb::http::StatusCode;

namespace
{

constexpr std::string_view kBearerPrefix = "Bearer ";

bool AsciiCaseEqual(std::string_view a, std::string_view b)
{
    if (a.size() != b.size())
        return false;
    for (std::size_t i = 0; i < a.size(); ++i)
    {
        const auto ca = static_cast<unsigned char>(a[i]);
        const auto cb = static_cast<unsigned char>(b[i]);
        if (std::tolower(ca) != std::tolower(cb))
            return false;
    }
    return true;
}

/// 常量时间比较，避免 token 逐字节比较被计时侧信道利用。
bool ConstantTimeEquals(std::string_view a, std::string_view b)
{
    if (a.size() != b.size())
        return false;
    unsigned char diff = 0;
    for (std::size_t i = 0; i < a.size(); ++i)
        diff |= static_cast<unsigned char>(a[i]) ^ static_cast<unsigned char>(b[i]);
    return diff == 0;
}

std::string EscapeLabel(std::string_view v)
{
    std::string out;
    out.reserve(v.size() + 8);
    for (const char c : v)
    {
        if (c == '\\' || c == '"')
        {
            out.push_back('\\');
            out.push_back(c);
        }
        else if (c == '\n')
        {
            out += "\\n";
        }
        else
        {
            out.push_back(c);
        }
    }
    return out;
}

/// 从查询串提取 level=xxx（解码 %XX 的简单实现）。
bool ParseLevelFromQuery(std::string_view query, std::string& level)
{
    std::size_t pos = 0;
    while (pos <= query.size())
    {
        const std::size_t amp  = query.find('&', pos);
        const auto        part = query.substr(pos, amp == std::string_view::npos ? std::string_view::npos : amp - pos);
        const std::size_t eq   = part.find('=');
        if (eq != std::string_view::npos && part.substr(0, eq) == "level")
        {
            const auto value = part.substr(eq + 1);
            if (!value.empty())
            {
                level.assign(value.begin(), value.end());
                return true;
            }
        }
        if (amp == std::string_view::npos)
            break;
        pos = amp + 1;
    }
    return false;
}

} // namespace

bool ParseLogLevelRequest(std::string_view body,
                          std::string_view query,
                          std::string& level,
                          std::string& err)
{
    level.clear();
    const std::string_view trimmed = strutil::trim_view(body);
    if (!trimmed.empty())
    {
        const std::string body_str(trimmed);
        auto parsed = glz::read_json<AdminLogLevelInput>(body_str);
        if (!parsed)
        {
            err = "请求体不是合法 JSON（期望 {\"level\":\"debug\"}）";
            return false;
        }
        if (parsed->level.empty())
        {
            err = "JSON 缺少 level 字段";
            return false;
        }
        level = strutil::trim(parsed->level);
        if (level.empty())
        {
            err = "level 字段为空";
            return false;
        }
        return true;
    }

    if (ParseLevelFromQuery(query, level))
        return true;

    err = "缺少 level 参数（JSON body {\"level\":\"debug\"} 或 ?level=debug）";
    return false;
}

// ───────────────────────────────────────────────────────────────────────────

struct AdminServer::Impl
{
    using HttpServer = gb::http::Server<gb::http::HTTP>;
    using Response   = HttpServer::Response;
    using Request    = HttpServer::Request;

    HttpServer http;
    std::thread thread;

    std::string app_name;
    int         app_type{0};
    std::string version;
    std::string build_time;
    std::string token;

    std::chrono::steady_clock::time_point started_at{std::chrono::steady_clock::now()};

    mutable std::mutex                checks_mutex;
    std::map<std::string, ReadyCheck> checks;

    // ── 鉴权 ──────────────────────────────────────────────────────────────
    bool Authorize(const std::shared_ptr<Request>& req,
                   const char* op,
                   const std::shared_ptr<Response>& res)
    {
        std::string provided;
        auto        range = req->header.equal_range("Authorization");
        for (auto it = range.first; it != range.second; ++it)
        {
            const std::string_view value(it->second);
            if (value.size() > kBearerPrefix.size() &&
                AsciiCaseEqual(value.substr(0, kBearerPrefix.size()), kBearerPrefix))
            {
                provided = std::string(strutil::trim_view(value.substr(kBearerPrefix.size())));
                break;
            }
        }

        if (provided.empty() || !ConstantTimeEquals(provided, token))
        {
            LOG_WARN("[Admin] auth failed op={} path={} remote={}",
                     op, req->path, req->remote_endpoint_address());
            res->write(StatusCode::client_error_unauthorized,
                       gb::http::ToJson(ApiResponse{1, "unauthorized"}),
                       {{"Content-Type", "application/json"}, {"WWW-Authenticate", "Bearer"}});
            res->send();
            return false;
        }
        return true;
    }

    // ── 处理器 ────────────────────────────────────────────────────────────
    void HandleHealth(const std::shared_ptr<Response>& res)
    {
        SendJson(res, StatusCode::success_ok, AdminHealthBody{"ok"});
    }

    void HandleReadyz(const std::shared_ptr<Response>& res)
    {
        std::vector<std::pair<std::string, ReadyCheck>> snapshot;
        {
            std::lock_guard<std::mutex> lock(checks_mutex);
            snapshot.reserve(checks.size());
            for (const auto& [name, fn] : checks)
                snapshot.emplace_back(name, fn);
        }

        AdminReadyBody body;
        body.status = "ready";
        body.app    = app_name;
        bool all_ok = true;
        for (const auto& [name, fn] : snapshot)
        {
            bool        ok     = false;
            std::string detail = "check not set";
            if (fn)
            {
                try
                {
                    auto result = fn();
                    ok          = result.first;
                    detail      = std::move(result.second);
                }
                catch (const std::exception& e)
                {
                    ok     = false;
                    detail = std::string("check threw: ") + e.what();
                }
                catch (...)
                {
                    ok     = false;
                    detail = "check threw unknown exception";
                }
            }
            if (!ok)
                all_ok = false;
            body.checks.push_back(AdminCheckItem{name, ok, detail});
        }

        if (!all_ok)
            body.status = "not_ready";
        SendJson(res, all_ok ? StatusCode::success_ok : StatusCode::server_error_service_unavailable, body);
    }

    void HandleMetrics(const std::shared_ptr<Request>& req, const std::shared_ptr<Response>& res)
    {
        if (!Authorize(req, "metrics", res))
            return;

        const double uptime =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - started_at).count();

        std::string out;
        out += "# HELP gb_uptime_seconds Process uptime in seconds.\n";
        out += "# TYPE gb_uptime_seconds gauge\n";
        char buf[80];
        std::snprintf(buf, sizeof(buf), "gb_uptime_seconds %.3f\n", uptime);
        out += buf;
        out += "# HELP gb_build_info Build information.\n";
        out += "# TYPE gb_build_info gauge\n";
        out += "gb_build_info{app=\"" + EscapeLabel(app_name) + "\",version=\"" + EscapeLabel(version) +
               "\"} 1\n";
        gb::metrics::RegisterBuiltinHelp();
        out += gb::metrics::Registry::Instance().Render();

        res->write(StatusCode::success_ok, out,
                   {{"Content-Type", "text/plain; version=0.0.4; charset=utf-8"}});
        res->send();
    }

    void HandleVersion(const std::shared_ptr<Request>& req, const std::shared_ptr<Response>& res)
    {
        if (!Authorize(req, "version", res))
            return;
        SendJson(res, StatusCode::success_ok,
                 AdminVersionBody{app_name, app_type, version, build_time});
    }

    void HandleLogLevel(const std::shared_ptr<Request>& req, const std::shared_ptr<Response>& res)
    {
        if (!Authorize(req, "log.level", res))
            return;

        const std::string body = req->content.string();
        std::string       level;
        std::string       err;
        if (!ParseLogLevelRequest(body, req->query_string, level, err))
        {
            LOG_WARN("[Admin] op=log.level remote={} result=bad_request reason={}",
                     req->remote_endpoint_address(), err);
            SendJson(res, StatusCode::client_error_bad_request, ApiResponse{1, err});
            return;
        }

        std::string level_err;
        if (!gb::logcfg::SetRuntimeLevel(level, level_err))
        {
            LOG_WARN("[Admin] op=log.level level={} remote={} result=bad_request reason={}",
                     level, req->remote_endpoint_address(), level_err);
            SendJson(res, StatusCode::client_error_bad_request, ApiResponse{1, level_err});
            return;
        }

        const std::string applied = gb::logcfg::CurrentLevelName();
        LOG_INFO("[Admin] op=log.level level={} applied={} remote={} result=ok",
                 level, applied, req->remote_endpoint_address());
        SendJson(res, StatusCode::success_ok, AdminLogLevelBody{applied});
    }

    // ── Lua 热重载 GM 命令 ────────────────────────────────────────────────
    bool ParseLuaReloadInput(const std::shared_ptr<Request>& req,
                             AdminLuaReloadInput& input,
                             std::vector<uint32_t>& workers,
                             std::string& err)
    {
        const std::string body = strutil::trim(req->content.string());
        if (body.empty())
            return true;
        auto parsed = glz::read_json<AdminLuaReloadInput>(body);
        if (!parsed)
        {
            err = "请求体不是合法 JSON（期望 {\"dry_run\":false,\"workers\":[0]}）";
            return false;
        }
        input = *parsed;
        for (const int w : input.workers)
        {
            if (w < 0)
            {
                err = "workers 含非法 worker 编号";
                return false;
            }
            workers.push_back(static_cast<uint32_t>(w));
        }
        return true;
    }

    AdminLuaReloadBody ToReloadBody(const gb::lua_reload::ReloadResult& rr) const
    {
        AdminLuaReloadBody body;
        body.ok      = rr.ok;
        body.dry_run = rr.dry_run;
        body.from    = rr.from;
        body.to      = rr.to;
        body.error   = rr.error;
        for (const auto& w : rr.workers)
            body.workers.push_back(AdminLuaWorkerOutcome{w.worker, w.ok, w.error});
        return body;
    }

    void HandleLuaReload(const std::shared_ptr<Request>& req,
                         const std::shared_ptr<Response>& res,
                         bool rollback)
    {
        const char* op = rollback ? "lua.rollback" : "lua.reload";
        if (!Authorize(req, op, res))
            return;

        AdminLuaReloadInput input;
        std::vector<uint32_t> workers;
        std::string err;
        if (!ParseLuaReloadInput(req, input, workers, err))
        {
            LOG_WARN("[Admin] op={} remote={} result=bad_request reason={}",
                     op, req->remote_endpoint_address(), err);
            SendJson(res, StatusCode::client_error_bad_request, ApiResponse{1, err});
            return;
        }

        auto& mgr = gb::lua_reload::LuaReloadManager::Instance();
        auto  rr  = rollback ? mgr.Rollback(workers) : mgr.Reload(input.dry_run, workers);

        LOG_INFO("[Admin] op={} from={} to={} dry_run={} workers={} remote={} result={} error={}",
                 op, rr.from, rr.to, rr.dry_run, rr.workers.size(),
                 req->remote_endpoint_address(), rr.ok ? "ok" : "fail", rr.error);

        SendJson(res, rr.ok ? StatusCode::success_ok : StatusCode::client_error_bad_request,
                 ToReloadBody(rr));
    }

    void HandleLuaStatus(const std::shared_ptr<Request>& req, const std::shared_ptr<Response>& res)
    {
        if (!Authorize(req, "lua.status", res))
            return;
        const auto st = gb::lua_reload::LuaReloadManager::Instance().GetStatus();
        SendJson(res, StatusCode::success_ok,
                 AdminLuaStatusBody{st.current, st.last_good, st.watch, st.last_action,
                                    st.last_result, st.last_time});
    }

    // ── 路由注册 ──────────────────────────────────────────────────────────
    void RegisterRoutes()
    {
        auto& r = http.resource;
        r["^/healthz$"]["GET"] = [this](std::shared_ptr<Response> res, std::shared_ptr<Request>) {
            HandleHealth(res);
        };
        r["^/livez$"]["GET"] = [this](std::shared_ptr<Response> res, std::shared_ptr<Request>) {
            HandleHealth(res);
        };
        r["^/readyz$"]["GET"] = [this](std::shared_ptr<Response> res, std::shared_ptr<Request>) {
            HandleReadyz(res);
        };
        r["^/metrics$"]["GET"] = [this](std::shared_ptr<Response> res, std::shared_ptr<Request> req) {
            HandleMetrics(req, res);
        };
        r["^/version$"]["GET"] = [this](std::shared_ptr<Response> res, std::shared_ptr<Request> req) {
            HandleVersion(req, res);
        };
        r["^/admin/log/level$"]["POST"] = [this](std::shared_ptr<Response> res,
                                                 std::shared_ptr<Request> req) {
            HandleLogLevel(req, res);
        };
        r["^/admin/lua/reload$"]["POST"] = [this](std::shared_ptr<Response> res,
                                                  std::shared_ptr<Request> req) {
            HandleLuaReload(req, res, false);
        };
        r["^/admin/lua/rollback$"]["POST"] = [this](std::shared_ptr<Response> res,
                                                    std::shared_ptr<Request> req) {
            HandleLuaReload(req, res, true);
        };
        r["^/admin/lua/status$"]["GET"] = [this](std::shared_ptr<Response> res,
                                                 std::shared_ptr<Request> req) {
            HandleLuaStatus(req, res);
        };

        auto not_found = [](std::shared_ptr<Response> res, std::shared_ptr<Request>) {
            SendJson(res, StatusCode::client_error_not_found, ApiResponse{1, "not found"});
        };
        for (const char* method : {"GET", "POST", "PUT", "DELETE", "PATCH", "HEAD", "OPTIONS"})
            http.default_resource[method] = not_found;
    }
};

// ───────────────────────────────────────────────────────────────────────────

AdminServer::AdminServer() = default;

AdminServer::~AdminServer()
{
    Stop();
    impl_.reset();
}

void AdminServer::AddReadyCheck(std::string name, ReadyCheck check)
{
    if (!impl_)
        impl_ = std::make_unique<Impl>();
    std::lock_guard<std::mutex> lock(impl_->checks_mutex);
    impl_->checks[std::move(name)] = std::move(check);
}

bool AdminServer::Start(const ops::AdminEndpointConfig& cfg,
                        std::string app_name,
                        int app_type,
                        std::string version,
                        std::string build_time,
                        std::string& err)
{
    if (running_.load())
    {
        err = "admin server already running";
        return false;
    }
    if (!impl_)
        impl_ = std::make_unique<Impl>();

    impl_->app_name   = std::move(app_name);
    impl_->app_type   = app_type;
    impl_->version    = std::move(version);
    impl_->build_time = std::move(build_time);
    impl_->token      = cfg.token;
    impl_->started_at = std::chrono::steady_clock::now();
    impl_->RegisterRoutes();

    impl_->http.config.address          = cfg.ip;
    impl_->http.config.port             = cfg.port;
    impl_->http.config.thread_pool_size = 1;
    impl_->http.config.reuse_address    = true;

    try
    {
        const uint16_t port = impl_->http.bind();
        bound_port_.store(port);
    }
    catch (const std::exception& e)
    {
        err = "绑定 " + cfg.ip + ":" + std::to_string(cfg.port) + " 失败: " + e.what();
        return false;
    }

    running_.store(true);
    impl_->thread = std::thread([impl = impl_.get()]() { impl->http.accept_and_run(); });
    return true;
}

void AdminServer::Stop()
{
    if (!impl_)
    {
        running_.store(false);
        return;
    }
    Impl* raw = impl_.get();
    if (running_.exchange(false))
    {
        if (raw->http.io_context)
        {
            // 在 IO 线程上下文中关闭 acceptor/连接并停止 io_context，避免跨线程操作
            auto* http_ctx = raw->http.io_context.get();
            auto  impl_ptr = raw;
            asio::post(*http_ctx, [impl_ptr]() { impl_ptr->http.stop(); });
        }
        if (raw->thread.joinable())
            raw->thread.join();
    }
}

} // namespace gb
