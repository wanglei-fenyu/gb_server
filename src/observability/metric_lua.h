#pragma once
// Lua 热重载指标：重载结果计数与各 Worker 当前生效版本。
#include "observability/metric_group.h"

#include <string_view>

namespace gb::metrics
{

class LuaReloadMetrics : public MetricGroup
{
public:
    LuaReloadMetrics() : LuaReloadMetrics(Registry::Instance()) {}
    explicit LuaReloadMetrics(Registry& reg) : MetricGroup(reg)
    {
        Help("gb_lua_reload_total", "Total Lua script hot-reload attempts.");
        Help("gb_lua_version_info", "Currently applied Lua script version per worker (1=active).");
    }

    void OnReload(std::string_view result) const { reg_.Inc("gb_lua_reload_total", {{"result", result}}); }

    void SetVersion(std::string_view worker, std::string_view version, bool active) const
    {
        reg_.SetGauge("gb_lua_version_info",
                      {{"worker", worker}, {"version", version}}, active ? 1.0 : 0.0);
    }
};

} // namespace gb::metrics
