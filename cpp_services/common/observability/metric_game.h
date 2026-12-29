#pragma once
// game_server 业务指标（每个 GameTcpHandlers 实例持有一份）。
#include "observability/metric_group.h"

#include <string_view>

namespace gb::metrics
{

class GameMetrics : public MetricGroup
{
public:
    GameMetrics() : GameMetrics(Registry::Instance()) {}
    explicit GameMetrics(Registry& reg) : MetricGroup(reg)
    {
        Help("gb_game_client_msg_total", "Total client messages accepted and echoed by game_server.");
        Help("gb_game_client_msg_dropped_total", "Total client messages dropped by game_server.");
        Help("gb_game_player_offline_total", "Total player offline notifications by result.");
        Help("gb_game_enter_scene_total", "Total enter-scene requests by result.");
        Help("gb_game_player_data_get_total", "Total player-data get requests by result.");
        Help("gb_game_player_data_set_total", "Total player-data set requests by result.");
    }

    void OnClientMessageAccepted() const { reg_.Inc("gb_game_client_msg_total"); }
    void OnClientMessageDropped(std::string_view reason) const
    {
        reg_.Inc("gb_game_client_msg_dropped_total", {{"reason", reason}});
    }
    void OnPlayerOffline(std::string_view result) const
    {
        reg_.Inc("gb_game_player_offline_total", {{"result", result}});
    }
    void OnEnterScene(std::string_view result) const
    {
        reg_.Inc("gb_game_enter_scene_total", {{"result", result}});
    }
    void OnPlayerDataGet(std::string_view result) const
    {
        reg_.Inc("gb_game_player_data_get_total", {{"result", result}});
    }
    void OnPlayerDataSet(std::string_view result) const
    {
        reg_.Inc("gb_game_player_data_set_total", {{"result", result}});
    }
};

} // namespace gb::metrics
