module;
#include "auth/auth.pb.h"
#include "route/route.pb.h"
#include "player/player_login.pb.h"
#include "game/game_client.pb.h"

#include <string>
#include <vector>
#include <asio.hpp>
#include <asio/error.hpp>
#include <atomic>
#include <cstdint>
#include <map>
#include <functional>
#include <memory>
module gb.server.game.core;
import gb.contracts;
import gb.middleware.etcd;
namespace gb::game
{

LoginRequest ToLoginRequest(const PlayerLoginReq& req)
{
    LoginRequest r;
    r.player_id = req.player_id();
    r.username  = req.username();
    r.token     = req.token();
    r.epoch     = req.epoch();
    return r;
}

void FromLoginReply(PlayerLoginResp& resp, const LoginReply& reply)
{
    resp.set_code(reply.code);
    resp.set_message(reply.message);
    if (reply.code != kLoginOk)
        return;
    resp.set_player_id(reply.player_id);
    resp.set_gate_addr(reply.gate_addr);
    resp.set_group(reply.group);
    resp.set_game_instance(reply.game_instance);
    resp.set_epoch(reply.epoch);
}

PlayerLoadData ToPlayerLoadData(const PlayerLoadResp& data)
{
    PlayerLoadData d;
    d.player_id = data.player_id();
    d.username  = data.username();
    d.level     = data.level();
    d.exp       = data.exp();
    return d;
}

GamePlayer BuildGamePlayer(const LoginRequest&   req,
                          int                   group,
                          int                   game_instance,
                          const std::string&    gate_addr,
                          const PlayerLoadData& data)
{
    GamePlayer p;
    p.player_id     = req.player_id;
    p.username      = data.username.empty() ? req.username : data.username;
    p.level         = data.level > 0 ? data.level : 1;
    p.exp           = data.exp;
    p.epoch         = req.epoch;
    p.group         = group;
    p.game_instance = game_instance;
    p.gate_addr     = gate_addr;
    p.token         = req.token;
    return p;
}

RouteRequest BuildRouteRequest(const GamePlayer& p, const std::string& subject)
{
    RouteRequest r;
    r.set_player_id(p.player_id);
    r.set_username(p.username);
    r.set_group(p.group);
    r.set_game_instance(p.game_instance);
    r.set_gate_addr(p.gate_addr);
    r.set_epoch(p.epoch);
    r.set_subject(subject);
    return r;
}

EchoMessage BuildEcho(const ClientMessage& msg)
{
    EchoMessage echo;
    echo.set_player_id(msg.player_id());
    echo.set_payload(msg.payload());
    echo.set_sequence(msg.sequence());
    return echo;
}

std::vector<std::string> GatewayAddrs(const std::vector<gb::ServiceInstance>& gateways)
{
    std::vector<std::string> addrs;
    addrs.reserve(gateways.size());
    for (const auto& g : gateways)
    {
        if (!g.tcp_addr.empty())
            addrs.push_back(g.tcp_addr);
    }
    return addrs;
}

std::string PlayerLoginSubject(int group, int instance)
{
    return gb::config::RuntimeConfig::GameSubject(group, instance) + ".player.login";
}

} // namespace gb::game
