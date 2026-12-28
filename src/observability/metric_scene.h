#pragma once
// scene_server 业务指标（每个 SceneWorkerLogic / SceneHandlers 实例持有一份）。
#include "observability/metric_group.h"

#include <cstddef>
#include <string_view>

namespace gb::metrics
{

class SceneMetrics : public MetricGroup
{
public:
    SceneMetrics() : SceneMetrics(Registry::Instance()) {}
    explicit SceneMetrics(Registry& reg) : MetricGroup(reg)
    {
        Help("gb_scene_instances", "Current scene instances owned by a shard.");
        Help("gb_scene_players", "Current players hosted by a shard.");
        Help("gb_scene_enter_total", "Total scene enter operations.");
        Help("gb_scene_leave_total", "Total scene leave operations.");
        Help("gb_scene_action_total", "Total scene actions processed.");
        Help("gb_scene_enter_forward_total", "Total scene enter requests forwarded.");
        Help("gb_scene_msg_dropped_total", "Total scene messages dropped.");
        Help("gb_scene_offline_ignored_total", "Total offline notifications ignored by scene_server.");
        Help("gb_scene_offline_removed_total", "Total players removed from scenes on offline.");
    }

    void SetInstances(std::string_view worker, size_t count) const
    {
        reg_.SetGauge("gb_scene_instances", {{"worker", worker}}, static_cast<double>(count));
    }
    void SetPlayers(std::string_view worker, size_t count) const
    {
        reg_.SetGauge("gb_scene_players", {{"worker", worker}}, static_cast<double>(count));
    }
    void OnEnter() const { reg_.Inc("gb_scene_enter_total"); }
    void OnLeave() const { reg_.Inc("gb_scene_leave_total"); }
    void OnAction() const { reg_.Inc("gb_scene_action_total"); }
    void OnEnterForward() const { reg_.Inc("gb_scene_enter_forward_total"); }
    void OnDropped(std::string_view reason) const
    {
        reg_.Inc("gb_scene_msg_dropped_total", {{"reason", reason}});
    }
    void OnOfflineIgnored() const { reg_.Inc("gb_scene_offline_ignored_total"); }
    void OnOfflineRemoved() const { reg_.Inc("gb_scene_offline_removed_total"); }
};

} // namespace gb::metrics
