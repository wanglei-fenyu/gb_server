#include "db_nats_handlers.h"

#include "protobuf/msg.pb.h"

#include "log/log.h"
#include "middleware/nats/nats_manager.h"
#include "misc/config_loader.h"
#include "misc/nats_subject.h"
#include "network/router/message_type.h"
#include "worker/worker_manager.h"

#include <iterator>
#include <utility>

namespace gb::db
{

namespace
{

/// 注册/登录只带 username：用 PlayerPicker 的同一套 hash 得到 player_id 作分片 key，
/// 保证同一玩家的 register / login / load / route.* 都落到同一个分片。
uint64_t UsernameKey(const std::string& username)
{
    return username.empty() ? 0 : MakePlayerId(username);
}

uint64_t RegisterReqKey(const gb::Meta& meta, const std::vector<uint8_t>& data)
{
    RegisterReq req;
    if (req.ParseFromArray(data.data(), static_cast<int>(data.size())))
    {
        const uint64_t key = UsernameKey(req.username());
        if (key != 0)
            return key;
    }
    return meta.user_unique_id;
}

uint64_t LoginReqKey(const gb::Meta& meta, const std::vector<uint8_t>& data)
{
    LoginReq req;
    if (req.ParseFromArray(data.data(), static_cast<int>(data.size())))
    {
        const uint64_t key = UsernameKey(req.username());
        if (key != 0)
            return key;
    }
    return meta.user_unique_id;
}

uint64_t PlayerLoadReqKey(const gb::Meta& meta, const std::vector<uint8_t>& data)
{
    PlayerLoadReq req;
    if (req.ParseFromArray(data.data(), static_cast<int>(data.size())))
    {
        if (req.player_id() != 0)
            return req.player_id();
        const uint64_t key = UsernameKey(req.username());
        if (key != 0)
            return key;
    }
    return meta.user_unique_id;
}

uint64_t RouteRequestKey(const gb::Meta& meta, const std::vector<uint8_t>& data)
{
    RouteRequest req;
    if (req.ParseFromArray(data.data(), static_cast<int>(data.size())))
    {
        if (req.player_id() != 0)
            return req.player_id();
        const uint64_t key = UsernameKey(req.username());
        if (key != 0)
            return key;
    }
    return meta.user_unique_id;
}

/// gb.db.req 汇聚了 db 的全部请求编号：按 meta.type 选用对应的身份补全器，
/// 保证未填 meta.user_unique_id 的老消息（如 Go login 的注册/登录）也能按同一玩家分片。
uint64_t DbRequestKey(const gb::Meta& meta, const std::vector<uint8_t>& data)
{
    switch (meta.type)
    {
    case gb::MT_Auth_Register: return RegisterReqKey(meta, data);
    case gb::MT_Auth_Login:    return LoginReqKey(meta, data);
    case gb::MT_Player_Load:   return PlayerLoadReqKey(meta, data);
    case gb::MT_Route_Pick:
    case gb::MT_Route_Get:
    case gb::MT_Route_Set:
    case gb::MT_Route_Del:     return RouteRequestKey(meta, data);
    default:                   return meta.user_unique_id;
    }
}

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
    // db 的账号/花名册都在外部 PG/Redis：全部请求统一走 gb.db.req + 队列组 db-svc
    // （一条请求只被其中一个 db 进程处理）；按 meta.type 分发到 7 个业务回调，
    // 由 Router 按 body/meta 里的 player_id 选中逻辑 Worker，同一玩家的
    // register/login/load/route.* 始终落在同一片。
    // 另有一条定向通道 gb.db.req.<本实例号>：不带队列组，只有本进程收到，
    // 供运维/灰度单独给某个 db 实例发消息，与任意层是不重叠的两段地址空间。
    // 两条订阅都通过 RegisterShardTypeHandler 登记，ActivateSharded 统一激活，
    // 消息到了走同一套 Router + 按 type 查回调的分发骨架。
    auto*             mgr      = NatsManager::Instance();
    const std::string queue    = nats::QueueName("db");
    const std::string subject  = nats::Any("db", "req");
    const std::string directed = nats::Instance(
        "db", "req", gb::config::ConfigLoader::Instance()->InstanceId());
    const size_t      wi       = WorkerManager::Instance()->CurrentWorkerIndex();

    const struct TypeHandler
    {
        uint32_t    type;
        NatsHandler fn;
    } handlers[] = {
        {gb::MT_Auth_Register, [this](const Meta& m, const std::vector<uint8_t>& d, const std::string& r) { OnRegister(m, d, r); }},
        {gb::MT_Auth_Login,    [this](const Meta& m, const std::vector<uint8_t>& d, const std::string& r) { OnLogin(m, d, r); }},
        {gb::MT_Player_Load,   [this](const Meta& m, const std::vector<uint8_t>& d, const std::string& r) { OnPlayerLoad(m, d, r); }},
        {gb::MT_Route_Get,     [this](const Meta& m, const std::vector<uint8_t>& d, const std::string& r) { OnRouteGet(m, d, r); }},
        {gb::MT_Route_Set,     [this](const Meta& m, const std::vector<uint8_t>& d, const std::string& r) { OnRouteSet(m, d, r); }},
        {gb::MT_Route_Del,     [this](const Meta& m, const std::vector<uint8_t>& d, const std::string& r) { OnRouteDel(m, d, r); }},
        {gb::MT_Route_Pick,    [this](const Meta& m, const std::vector<uint8_t>& d, const std::string& r) { OnRoutePick(m, d, r); }},
    };
    for (const auto& h : handlers)
    {
        mgr->RegisterShardTypeHandler(subject, queue, wi, h.type, h.fn, DbRequestKey);
        if (!directed.empty())
            mgr->RegisterShardTypeHandler(directed, "", wi, h.type, h.fn, DbRequestKey);
    }
    LOG_INFO("DbNatsHandlers: {} 个消息编号已登记到 {}（worker={}，队列组 {}）与定向 {}",
             std::size(handlers), subject, wi, queue,
             directed.empty() ? "未生成（实例号无效）" : directed);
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
    // 但若调用方明确排除了某个刚失败的实例，旧记录不能再粘住。
    deps_.routes->AsyncGet(player_id,
        [this, reply_to, req_meta = meta, req](int code, const PlayerRoute& existing) {
            if (code == 0 && existing.epoch > 0 && !existing.subject.empty() &&
                existing.game_instance != req.exclude_game_instance())
            {
                auto resp = MakeRouteReply(0, "sticky");
                FillRouteReply(resp, existing);
                Reply(reply_to, req_meta, resp);
                return;
            }

            // 首次登录（或原 game 已下线）：一致性 hash 定组 + 组内挑最闲
            gb::GameNode chosen;
            std::string  err;
            if (!deps_.ring)
            {
                Reply(reply_to, req_meta, MakeRouteReply(1, "group ring unavailable"));
                return;
            }
            if (!deps_.ring->Sync(&err))
                LOG_WARN("DbNatsHandlers: sync group ring failed: {}", err);
            auto picker = deps_.ring->Picker();
            if (!picker ||
                !picker->PickGame(req.player_id(), CandidateNodes(req.exclude_game_instance()),
                                  chosen, err))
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

std::vector<gb::GameNode> DbNatsHandlers::CandidateNodes(int exclude_instance) const
{
    std::vector<gb::GameNode> nodes;
    if (!deps_.games)
        return nodes;
    // 目录只收录存活实例（etcd 租约到期自动删键），因此出现即健康；
    // load / capacity 由 game 的 EtcdLoadReporter 周期写回同一 JSON。
    const auto games = deps_.games->Instances("game");
    nodes.reserve(games.size());
    for (const auto& inst : games)
    {
        if (inst.instance <= 0 || inst.group < 0 || inst.instance == exclude_instance)
            continue;
        gb::GameNode n;
        n.group    = inst.group;
        n.instance = inst.instance;
        n.load     = inst.load;
        n.capacity = inst.capacity > 0
                         ? inst.capacity
                         : (deps_.runtime ? deps_.runtime->player_route.capacity_per_game : 0);
        n.healthy  = true;
        // 机器性能权重（-w）：组内有效容量 = capacity * weight，权重高更闲、分更多玩家。
        n.weight   = inst.weight > 0 ? inst.weight : 1;
        n.subject  = gb::config::RuntimeConfig::GameSubject(n.group, n.instance);
        nodes.push_back(std::move(n));
    }
    return nodes;
}

} // namespace gb::db
