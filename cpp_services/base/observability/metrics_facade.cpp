module;
#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>
#include <cstdio>
#include <utility>

#include <lua.hpp>
#include <asio.hpp>
#include <asio/error.hpp>
module gb.base.metrics;

namespace gb::metrics
{

Metrics& Metrics::Instance()
{
    static Metrics instance;
    return instance;
}

Metrics::Metrics(Registry& reg)
    : reg_(reg)
    , connections_(reg)
    , messages_(reg)
    , rpc_(reg)
    , backpressure_(reg)
    , redis_(reg)
    , pg_(reg)
    , nats_(reg)
    , etcd_(reg)
    , lua_reload_(reg)
    , auth_(reg)
    , thread_pool_(reg)
{
    RegisterHelp();
}

void Metrics::RegisterHelp()
{
    reg_.SetHelp("gb_uptime_seconds", "Process uptime in seconds.");
    reg_.SetHelp("gb_build_info", "Build information.");
    // 各分组在构造时已登记自身 HELP；此处供兼容调用方显式刷新。
}

void Metrics::SetBuildInfo(std::string_view app, std::string_view version)
{
    std::lock_guard<std::mutex> lock(build_mutex_);
    app_name_.assign(app);
    version_.assign(version);
}

std::string Metrics::EscapeLabel(std::string_view value)
{
    std::string out;
    out.reserve(value.size() + 8);
    for (const char c : value)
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

std::string Metrics::Render() const
{
    const double uptime =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - started_at_).count();

    std::string app;
    std::string version;
    {
        std::lock_guard<std::mutex> lock(build_mutex_);
        app     = app_name_;
        version = version_;
    }

    std::string out;
    out += "# HELP gb_uptime_seconds Process uptime in seconds.\n";
    out += "# TYPE gb_uptime_seconds gauge\n";
    char buf[80];
    std::snprintf(buf, sizeof(buf), "gb_uptime_seconds %.3f\n", uptime);
    out += buf;
    out += "# HELP gb_build_info Build information.\n";
    out += "# TYPE gb_build_info gauge\n";
    out += "gb_build_info{app=\"" + EscapeLabel(app) + "\",version=\"" + EscapeLabel(version) +
           "\"} 1\n";
    out += reg_.Render();
    return out;
}

} // namespace gb::metrics
