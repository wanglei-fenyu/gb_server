#include "db_nats_handlers.h"

#include "protobuf/msg.pb.h"

#include "log/log.h"

#include <utility>

namespace gb::db
{

namespace
{

RouteReply MakeRouteReply(int code, const std::string& message)
{
    RouteReply r;
    r.set_code(code);
    r.set_message(message);
    return r;
}

void FillRouteReply(RouteReply& r, const PlayerRoute& route)
{
    r.set_player_id(route.player_id);
    r.set_group(route.group);
    r.set_game_instance(route.game_instance);
    r.set_gate_addr(route.gate_addr);
    r.set_epoch(route.epoch);
    r.set_subject(route.subject);
}

} // namespace

void DbNatsHandlers::Register()
{
    auto* mgr = NatsManager::Instance();
    mgr->Subscribe("gb.auth.register", [this](const Meta& m, const std::vector<uint8_t>& d, const std::string& r) { OnRegister(m, d, r); });
    mgr->Subscribe("gb.auth.login",    [this](const Meta& m, const std::vector<uint8_t>& d, const std::string& r) { OnLogin(m, d, r); });
    mgr->Subscribe("gb.player.load",   [this](const Meta& m, const std::vector<uint8_t>& d, const std::string& r) { OnPlayerLoad(m, d, r); });
    mgr->Subscribe("gb.player.route.get",  [this](const Meta& m, const std::vector<uint8_t>& d, const std::string& r) { OnRouteGet(m, d, r); });
    mgr->Subscribe("gb.player.route.set",  [this](const Meta& m, const std::vector<uint8_t>& d, const std::string& r) { OnRouteSet(m, d, r); });
    mgr->Subscribe("gb.player.route.del",  [this](const Meta& m, const std::vector<uint8_t>& d, const std::string& r) { OnRouteDel(m, d, r); });
    mgr->Subscribe("gb.player.route.pick", [this](const Meta& m, const std::vector<uint8_t>& d, const std::string& r) { OnRoutePick(m, d, r); });
    LOG_INFO("DbNatsHandlers: 7 个 subject 已订阅");
}

gb::Meta DbNatsHandlers::ResponseMeta(const gb::Meta& req)
{
    gb::Meta r;
    r.mode           = gb::MsgMode::Response;
    r.user_unique_id = req.user_unique_id;
    r.type           = req.type;
    r.method         = req.method;
    r.sequence       = req.sequence;
    return r;
}

bool DbNatsHandlers::Parse(const std::vector<uint8_t>& data, google::protobuf::Message& msg)
{
    return msg.ParseFromArray(data.data(), static_cast<int>(data.size()));
}

void DbNatsHandlers::Reply(const std::string& reply_to, const gb::Meta& req,
                           const google::protobuf::Message& msg)
{
    if (reply_to.empty())
        return;
    NatsManager::Instance()->Reply(reply_to, ResponseMeta(req), msg);
}

void DbNatsHandlers::OnRegister(const gb::Meta& meta, const std::vector<uint8_t>& data,
                                const std::string& reply_to)
{
    RegisterReq req;
    if (!Parse(data, req))
        return;
    deps_.auth->Register(req.username(), req.password(),
        [this, reply_to, req_meta = meta](const RegisterResult& r) {
            RegisterResp resp;
            resp.set_code(static_cast<int32_t>(r.code));
            resp.set_message(r.message);
            resp.set_player_id(r.player_id);
            Reply(reply_to, req_meta, resp);
        });
}

void DbNatsHandlers::OnLogin(const gb::Meta& meta, const std::vector<uint8_t>& data,
                             const std::string& reply_to)
{
    LoginReq req;
    if (!Parse(data, req))
        return;
    deps_.auth->Login(req.username(), req.password(),
        [this, reply_to, req_meta = meta](const LoginResult& r) {
            LoginResp resp;
            resp.set_code(static_cast<int32_t>(r.code));
            resp.set_message(r.message);
            resp.set_player_id(r.player_id);
            resp.set_token(r.token);
            Reply(reply_to, req_meta, resp);
        });
}

void DbNatsHandlers::OnPlayerLoad(const gb::Meta& meta, const std::vector<uint8_t>& data,
                                  const std::string& reply_to)
{
    PlayerLoadReq req;
    if (!Parse(data, req))
        return;
    deps_.auth->LoadPlayer(req.player_id(), req.username(),
        [this, reply_to, req_meta = meta](int code, const PlayerData& d) {
            PlayerLoadResp resp;
            resp.set_code(code);
            resp.set_player_id(d.player_id);
            resp.set_username(d.username);
            resp.set_level(d.level);
            resp.set_exp(d.exp);
            Reply(reply_to, req_meta, resp);
        });
}

void DbNatsHandlers::OnRouteGet(const gb::Meta& meta, const std::vector<uint8_t>& data,
                                const std::string& reply_to)
{
    RouteRequest req;
    if (!Parse(data, req))
        return;
    deps_.routes->AsyncGet(req.player_id(),
        [this, reply_to, req_meta = meta](int code, const PlayerRoute& route) {
            auto resp = MakeRouteReply(code, code == 0 ? "ok" : "route not found");
            if (code == 0) FillRouteReply(resp, route);
            Reply(reply_to, req_meta, resp);
        });
}

void DbNatsHandlers::OnRouteSet(const gb::Meta& meta, const std::vector<uint8_t>& data,
                                const std::string& reply_to)
{
    RouteRequest req;
    if (!Parse(data, req))
        return;
    PlayerRoute route;
    route.player_id     = req.player_id();
    route.username      = req.username();
    route.group         = req.group();
    route.game_instance = req.game_instance();
    route.gate_addr     = req.gate_addr();
    route.epoch         = req.epoch();
    route.subject       = req.subject();

    std::string err;
    if (!deps_.table->Set(route, err))
    {
        LOG_WARN("DbNatsHandlers: route set rejected: {}", err);
        Reply(reply_to, meta, MakeRouteReply(1, err));
        return;
    }
    deps_.routes->AsyncSet(route,
        [this, reply_to, req_meta = meta, route](int code) {
            auto resp = MakeRouteReply(code, code == 0 ? "ok" : "redis error");
            if (code == 0) FillRouteReply(resp, route);
            Reply(reply_to, req_meta, resp);
        });
}

void DbNatsHandlers::OnRouteDel(const gb::Meta& meta, const std::vector<uint8_t>& data,
                                const std::string& reply_to)
{
    RouteRequest req;
    if (!Parse(data, req))
        return;
    deps_.table->Del(req.player_id());
    deps_.routes->AsyncDel(req.player_id(),
        [this, reply_to, req_meta = meta](int code) {
            Reply(reply_to, req_meta, MakeRouteReply(code, code == 0 ? "ok" : "redis error"));
        });
}

void DbNatsHandlers::OnRoutePick(const gb::Meta& meta, const std::vector<uint8_t>& data,
                                 const std::string& reply_to)
{
    RouteRequest req;
    if (!Parse(data, req))
        return;
    const uint64_t player_id = req.player_id();
    if (player_id == 0)
    {
        Reply(reply_to, meta, MakeRouteReply(1, "player_id required"));
        return;
    }

    // 先看花名册：有有效记录就回原 game（粘性），这就是"再次登录不换地方"。
    deps_.routes->AsyncGet(player_id,
        [this, reply_to, req_meta = meta, req](int code, const PlayerRoute& existing) {
            if (code == 0 && existing.epoch > 0 && !existing.subject.empty())
            {
                auto resp = MakeRouteReply(0, "sticky");
                FillRouteReply(resp, existing);
                Reply(reply_to, req_meta, resp);
                return;
            }

            // 首次登录（或原 game 已下线）：一致性 hash 定组 + 组内挑最闲
            gb::GameNode chosen;
            std::string  err;
            if (!deps_.picker->PickGame(req.player_id(), CandidateNodes(), chosen, err))
            {
                LOG_WARN("DbNatsHandlers: route pick failed: {}", err);
                Reply(reply_to, req_meta, MakeRouteReply(1, err));
                return;
            }
            auto resp = MakeRouteReply(0, "picked");
            resp.set_player_id(req.player_id());
            resp.set_group(chosen.group);
            resp.set_game_instance(chosen.instance);
            resp.set_subject(chosen.subject);
            resp.set_epoch(deps_.table->NextEpoch(req.player_id()));
            Reply(reply_to, req_meta, resp);
        });
}

std::vector<gb::GameNode> DbNatsHandlers::CandidateNodes() const
{
    std::vector<gb::GameNode> nodes;
    if (!deps_.runtime)
        return nodes;
    for (const auto& [group, def] : deps_.runtime->groups)
    {
        for (int inst : def.game)
        {
            gb::GameNode n;
            n.group     = group;
            n.instance  = inst;
            n.healthy   = true;
            n.capacity  = deps_.runtime->player_route.capacity_per_game;
            n.subject   = gb::config::RuntimeConfig::GameSubject(group, inst);
            nodes.push_back(std::move(n));
        }
    }
    return nodes;
}

} // namespace gb::db
