// ============================================================================
// gb.runtime.http : lua_bridge — HttpLuaBridge 路由表与 register_http/ClearHttpLuaBridges
// ============================================================================
module;
#include <cstddef>
#include <exception>
#include <source_location>
#include <sol/sol.hpp>
#include <lua.hpp>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <mutex>
#include <string_view>
#include <cstdint>
#include <unordered_map>

export module gb.runtime.http : lua_bridge;
import gb.base.handoff;
import gb.base.log;
import gb.base.trace;
import gb.contracts;
import gb.net.base;
import gb.net.http;
import gb.runtime.network;
import gb.runtime.worker;
import gb.script.core;
export {
// HTTP Lua 路由桥 —— 把 Lua 注册的 HTTP handler 接入现有网络框架
//
// 线程模型（与 net.Listen 同构，对齐 Router 两种路由形式）：
//   - 注册（worker 线程，入口脚本 main.lua 广播执行）：sol::function 按 worker 分表存储，
//     归属各自 Lua state；路由配置（uid 提取方式）全局一份（幂等写）。
//   - 请求到达（IO 线程）：查路由配置 → 提取 uid → Router::GetExecutor(MT_Http, uid)
//     路由（uid==0 → main_worker / Policy::Stateful → 实体绑定 / Policy::Stateless → hash）。
//   - 执行（目标 worker 线程）：查【本 worker 自己的】func 表，owner 线程执行 Lua，
//     杜绝跨线程调用 sol::function。


namespace gb::http {

template <class socket_type>
class HttpLuaBridge
{
public:
    using ServerType = Server<socket_type>;
    using Response   = typename ServerType::Response;
    using Request    = typename ServerType::Request;

    static HttpLuaBridge& Instance()
    {
        static HttpLuaBridge instance;
        return instance;
    }

    // 挂载兜底 handler 到 server 的 default_resource（必须在 accept 之前调用）
    void BindServer(ServerType* server)
    {
        server_ = server;
        if (!server_)
            return;
        static const char* kMethods[] = {"GET", "POST", "PUT", "DELETE", "PATCH", "HEAD", "OPTIONS"};
        for (auto* m : kMethods)
            server_->default_resource[m] = MakeFallbackHandler();
    }

    // 测试收尾：在 Lua state 仍存活时释放本 bridge 持有的所有 sol::function，
    // 避免进程静态析构阶段单例析构到已关闭的 lua_State（堆损坏）。
    void Clear()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        route_cfg_.clear();
        worker_funcs_.clear();
    }

    // Lua 侧注册路由（worker 线程调用；广播注册，同 path 幂等）
    void Register(const std::string& method, const std::string& path,
                  sol::function func, const std::string& uid_source)
    {
        uint32_t worker_index = 0; // 默认 main_worker（主线程）
        auto     cur          = WorkerManager::Instance()->GetCurWorker();
        if (cur)
            worker_index = cur->GetIndex();

        std::lock_guard<std::mutex> lock(mutex_);
        route_cfg_[path][method]                 = RouteCfg{uid_source};
        worker_funcs_[worker_index][path][method] = std::move(func);
    }

private:
    HttpLuaBridge()                            = default;
    HttpLuaBridge(const HttpLuaBridge&)        = delete;
    HttpLuaBridge& operator=(const HttpLuaBridge&) = delete;

    struct RouteCfg
    {
        std::string uid_source; // "query:xxx" / "header:xxx" / ""（默认 uid=0 → main_worker）
    };

    using RouteTable  = std::unordered_map<std::string, std::unordered_map<std::string, RouteCfg>>;
    using FuncTable   = std::unordered_map<std::string, std::unordered_map<std::string, sol::function>>;
    using WorkerTable = std::unordered_map<uint32_t, FuncTable>;

    static uint64_t ExtractUid(const std::string& source, const std::shared_ptr<Request>& req)
    {
        if (source.empty() || !req)
            return 0;
        auto sep = source.find(':');
        if (sep == std::string::npos)
            return 0;
        auto kind = source.substr(0, sep);
        auto name = source.substr(sep + 1);
        if (kind == "query")
        {
            std::string_view qs(req->query_string);
            std::size_t      pos = 0;
            while (pos < qs.size())
            {
                auto amp  = qs.find('&', pos);
                auto part = qs.substr(pos, (amp == std::string_view::npos) ? std::string_view::npos : amp - pos);
                auto eq   = part.find('=');
                if (eq != std::string_view::npos && part.substr(0, eq) == name)
                    return std::strtoull(std::string(part.substr(eq + 1)).c_str(), nullptr, 10);
                if (amp == std::string_view::npos)
                    break;
                pos = amp + 1;
            }
            return 0;
        }
        if (kind == "header")
        {
            auto range = req->header.equal_range(name);
            if (range.first == range.second)
                return 0;
            return std::strtoull(range.first->second.c_str(), nullptr, 10);
        }
        return 0;
    }

    void Send404(const std::shared_ptr<Response>& res) const
    {
        if (!res)
            return;
        res->write(StatusCode::client_error_not_found, "Not Found");
        res->send();
    }

    std::function<void(std::shared_ptr<Response>, std::shared_ptr<Request>)> MakeFallbackHandler()
    {
        return [this](std::shared_ptr<Response> res, std::shared_ptr<Request> req) {
            const auto& method = req->method;
            const auto& path   = req->path;

            // 查路由配置（IO 线程读）
            RouteCfg cfg{};
            {
                std::lock_guard<std::mutex> lock(mutex_);
                auto pit = route_cfg_.find(path);
                if (pit == route_cfg_.end())
                {
                    Send404(res);
                    return;
                }
                auto mit = pit->second.find(method);
                if (mit == pit->second.end())
                {
                    Send404(res);
                    return;
                }
                cfg = mit->second;
            }

            // 提取路由键，按 Router 语义路由（uid==0→main / Stateful→实体 / Stateless→hash）
            uint64_t uid = ExtractUid(cfg.uid_source, req);
            auto executor = NetworkManager::Instance()->GetRouter().GetExecutor(MT_Http, uid);
            if (!executor.HasWorker())
            {
                Send404(res); // Stateful 未绑定实体 / worker 集为空
                return;
            }

            // 异步模式：handler 返回时不自动发送，由 Lua 侧（或 Response 析构兜底）发送
            res->set_async();

            // trace 上下文跨 Worker 线程传播（Request 已在 IO 线程解析 X-Trace-Id）
            const std::string trace_id = req->trace_id();

            executor.Dispatch([this, res, req, path, method, trace_id]() {
                gb::trace::ScopedTrace trace_scope(trace_id);
                sol::function func;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    uint32_t idx = 0;
                    auto     cur = WorkerManager::Instance()->GetCurWorker();
                    if (cur)
                        idx = cur->GetIndex();
                    auto wit = worker_funcs_.find(idx);
                    if (wit == worker_funcs_.end())
                    {
                        Send404(res);
                        return;
                    }
                    auto pit = wit->second.find(path);
                    if (pit == wit->second.end())
                    {
                        Send404(res);
                        return;
                    }
                    auto mit = pit->second.find(method);
                    if (mit == pit->second.end())
                    {
                        Send404(res);
                        return;
                    }
                    func = mit->second;
                }
                // owner 线程执行本 worker 自己的 Lua state
                try
                {
                    func(res, req);
                }
                catch (const std::exception& e)
                {
                    gb::log::Error(std::source_location::current(), "http lua handler error: {}", e.what());
                    Send404(res);
                }
                catch (...)
                {
                    gb::log::Error(std::source_location::current(), "http lua handler unknown error");
                    Send404(res);
                }
            });
        };
    }

    ServerType*          server_{nullptr};
    mutable std::mutex   mutex_;
    RouteTable           route_cfg_;    // path → method → {uid_source}：路由配置表
    WorkerTable          worker_funcs_; // worker_index → path → method → sol::function：Worker 处理器表
};

// HTTP / HTTPS 两套 bridge 的测试收尾清理（实现在 runtime_http-lua_bridge.cpp）。
void ClearHttpLuaBridges();

} // namespace gb::http

void register_http(std::shared_ptr<Script>& scriptPtr);
} // export
