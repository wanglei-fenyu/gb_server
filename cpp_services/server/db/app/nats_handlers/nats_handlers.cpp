module;
#include <source_location>
#include "auth/auth.pb.h"
#include "session/session.pb.h"
#include "route/route.pb.h"
#include "scene/scene.pb.h"
#include <iterator>
#include <utility>

#include <string>
#include <vector>
#include <cstdint>
#include <cstddef>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <google/protobuf/message.h>
#include <asio.hpp>
#include <asio/error.hpp>
#include <memory>
module gb.server.db.app;
import gb.base.config;
import gb.base.log;
import gb.base.metrics;
import gb.base.security;
import gb.contracts;
import gb.middleware.etcd;
import gb.middleware.nats;
import gb.middleware.redis;
import gb.net.http;
import gb.net.io;
import gb.runtime.app;
import gb.runtime.worker;
import gb.server.db.core;
namespace gb::db
{

namespace
{

/// 注册/登录只带 username：按 username 的稳定 hash 选分片 Worker，同账号的
/// register / login 落到同一片（认证服务各片共用、无分片状态）；load / route.*
/// 按 player_id 分片，同一玩家的路由读写与内存 RouteTable 落在同一片。
uint64_t UsernameKey(const std::string& username)
{
    return username.empty() ? 0 : gb::PlayerPicker::Hash("player:" + username);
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

uint64_t SessionVerifyReqKey(const gb::Meta& meta, const std::vector<uint8_t>& data)
{
    SessionVerifyReq req;
    if (req.ParseFromArray(data.data(), static_cast<int>(data.size())) &&
        req.player_id() != 0)
        return req.player_id();
    return meta.user_unique_id;
}

uint64_t SessionActivateReqKey(const gb::Meta& meta, const std::vector<uint8_t>& data)
{
    // 按 player_id 分片：与 route.set/get/del 同一片（同一玩家的活动在
    // 该片上串行），且激活读取的路由状态与请求一致。
    SessionActivateReq req;
    if (req.ParseFromArray(data.data(), static_cast<int>(data.size())) &&
        req.player_id() != 0)
        return req.player_id();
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

uint64_t SliceResolveReqKey(const gb::Meta& meta, const std::vector<uint8_t>& data)
{
    SliceResolveReq req;
    if (req.ParseFromArray(data.data(), static_cast<int>(data.size())) &&
        req.slice_id() != 0)
        return req.slice_id();
    return meta.user_unique_id;
}

uint64_t ScenePresenceReqKey(const gb::Meta& meta, const std::vector<uint8_t>& data)
{
    ScenePresenceRequest req;
    if (req.ParseFromArray(data.data(), static_cast<int>(data.size())) &&
        req.player_id() != 0)
        return req.player_id();
    return meta.user_unique_id;
}

/// db.req 汇聚了 db 的全部请求编号：按 meta.type 选用对应的身份补全器，
/// 保证未填 meta.user_unique_id 的老消息（如 Go login 的注册/登录）也能按同一玩家分片。
uint64_t DbRequestKey(const gb::Meta& meta, const std::vector<uint8_t>& data)
{
    switch (meta.type)
    {
    case gb::MT_Auth_Register: return RegisterReqKey(meta, data);
    case gb::MT_Auth_Login:    return LoginReqKey(meta, data);
    case gb::MT_Session_Verify: return SessionVerifyReqKey(meta, data);
    case gb::MT_Session_Activate: return SessionActivateReqKey(meta, data);
    case gb::MT_Player_Load:   return PlayerLoadReqKey(meta, data);
    case gb::MT_Route_Pick:
    case gb::MT_Route_Get:
    case gb::MT_Route_Set:
    case gb::MT_Route_Del:     return RouteRequestKey(meta, data);
    case gb::MT_Slice_Resolve: return SliceResolveReqKey(meta, data);
    case gb::MT_Scene_Presence_Get:
    case gb::MT_Scene_Presence_Bind:
    case gb::MT_Scene_Presence_Unbind:
        return ScenePresenceReqKey(meta, data);
    default:                   return meta.user_unique_id;
    }
}

ScenePresenceReply MakePresenceReply(int code, const std::string& message)
{
    ScenePresenceReply r;
    r.set_code(code);
    r.set_message(message);
    return r;
}

void FillPresenceReply(ScenePresenceReply& r, const PlayerScene& scene)
{
    r.set_player_id(scene.player_id);
    r.set_slice_id(scene.slice_id);
    r.set_scene_instance(scene.scene_instance);
    r.set_kcp_addr(scene.kcp_addr);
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
    // db 的账号/花名册都在外部 PG/Redis：全部请求统一走 db.req + 队列组 db-svc
    // （一条请求只被其中一个 db 进程处理）；按 meta.type 分发到 13 个业务回调，
    // 由 Router 按 body/meta 里的 player_id 选中逻辑 Worker，同一玩家的
    // register/login/load/route.* 始终落在同一片。
    // 另有一条定向通道 db.req.<本实例号>：不带队列组，只有本进程收到，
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
        {gb::MT_Session_Verify, [this](const Meta& m, const std::vector<uint8_t>& d, const std::string& r) { OnSessionVerify(m, d, r); }},
        {gb::MT_Session_Activate, [this](const Meta& m, const std::vector<uint8_t>& d, const std::string& r) { OnSessionActivate(m, d, r); }},
        {gb::MT_Player_Load,   [this](const Meta& m, const std::vector<uint8_t>& d, const std::string& r) { OnPlayerLoad(m, d, r); }},
        {gb::MT_Route_Get,     [this](const Meta& m, const std::vector<uint8_t>& d, const std::string& r) { OnRouteGet(m, d, r); }},
        {gb::MT_Route_Set,     [this](const Meta& m, const std::vector<uint8_t>& d, const std::string& r) { OnRouteSet(m, d, r); }},
        {gb::MT_Route_Del,     [this](const Meta& m, const std::vector<uint8_t>& d, const std::string& r) { OnRouteDel(m, d, r); }},
        {gb::MT_Route_Pick,    [this](const Meta& m, const std::vector<uint8_t>& d, const std::string& r) { OnRoutePick(m, d, r); }},
        {gb::MT_Slice_Resolve, [this](const Meta& m, const std::vector<uint8_t>& d, const std::string& r) { OnSliceResolve(m, d, r); }},
        {gb::MT_Scene_Presence_Get,    [this](const Meta& m, const std::vector<uint8_t>& d, const std::string& r) { OnScenePresenceGet(m, d, r); }},
        {gb::MT_Scene_Presence_Bind,   [this](const Meta& m, const std::vector<uint8_t>& d, const std::string& r) { OnScenePresenceBind(m, d, r); }},
        {gb::MT_Scene_Presence_Unbind, [this](const Meta& m, const std::vector<uint8_t>& d, const std::string& r) { OnScenePresenceUnbind(m, d, r); }},
    };
    for (const auto& h : handlers)
    {
        mgr->RegisterShardTypeHandler(subject, queue, wi, h.type, h.fn, DbRequestKey);
        if (!directed.empty())
            mgr->RegisterShardTypeHandler(directed, "", wi, h.type, h.fn, DbRequestKey);
    }
    gb::log::Info(std::source_location::current(), "DbNatsHandlers: {} 个消息编号已登记到 {}（worker={}，队列组 {}）与定向 {}",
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

void DbNatsHandlers::OnSessionVerify(const gb::Meta& meta, const std::vector<uint8_t>& data,
                                     const std::string& reply_to)
{
    SessionVerifyReq req;
    if (!Parse(data, req))
        return;
    if (!deps_.auth)
    {
        SessionVerifyResp resp;
        resp.set_code(2);
        resp.set_message("auth service unavailable");
        Reply(reply_to, meta, resp);
        return;
    }
    deps_.auth->VerifySession(req.token(), req.player_id(),
        [this, reply_to, req_meta = meta](const VerifyResult& r) {
            // 所有路径都只回一次包；成功路径还要读权威路由，因此回包动作收在一个
            // 捕获副本的 lambda 里，供同步失败分支和异步路由回调共用。
            auto reply_with = [this, reply_to, req_meta](int32_t code, const std::string& message,
                                                         uint64_t player_id,
                                                         const std::string& username,
                                                         uint64_t epoch) {
                SessionVerifyResp resp;
                resp.set_code(code);
                resp.set_message(message);
                resp.set_player_id(player_id);
                resp.set_username(username);
                resp.set_epoch(epoch);
                Reply(reply_to, req_meta, resp);
            };
            if (r.code != AuthCode::Ok)
            {
                reply_with(r.code == AuthCode::InvalidSession ? 1 : 2, r.message,
                           r.player_id, r.username, 0);
                return;
            }
            if (!deps_.routes)
            {
                reply_with(2, "route store unavailable", r.player_id, r.username, 0);
                return;
            }
            // token 有效不代表当前路由仍在（可能已被下线/回滚删除，或正在被新登录替换）：
            // scene 必须拿到玩家当前权威路由的 epoch 才能判断会话新旧；缺失/无 epoch
            // 一律拒绝，不能返回 code=0 但 epoch=0。
            const VerifyResult verified = r;
            deps_.routes->AsyncGet(verified.player_id,
                [reply_with = std::move(reply_with), verified](int code, const PlayerRoute& route) {
                    uint64_t epoch = 0;
                    const int route_result =
                        ResolveSessionEpoch(code, route, verified.player_id, epoch);
                    if (route_result == 0)
                    {
                        reply_with(0, verified.message, verified.player_id, verified.username,
                                   epoch);
                        return;
                    }
                    if (route_result == 1)
                    {
                        reply_with(1, code == -3 ? "route not found" : "route epoch unavailable",
                                   verified.player_id, verified.username, 0);
                        return;
                    }
                    reply_with(2, "route lookup failed", verified.player_id, verified.username, 0);
                });
        });
}

void DbNatsHandlers::OnSessionActivate(const gb::Meta& meta, const std::vector<uint8_t>& data,
                                         const std::string& reply_to)
{
    SessionActivateReq req;
    if (!Parse(data, req))
        return;
    if (req.token().empty() || req.username().empty() || req.player_id() == 0 || req.epoch() == 0)
    {
        SessionActivateResp resp;
        resp.set_code(1);
        resp.set_message("invalid request");
        Reply(reply_to, meta, resp);
        return;
    }
    if (!deps_.routes || !deps_.auth)
    {
        SessionActivateResp resp;
        resp.set_code(2);
        resp.set_message("service unavailable");
        Reply(reply_to, meta, resp);
        return;
    }
    // 先快速拒绝明显不匹配的路由（未写入 / 被更新的登录覆盖 / 已回滚删除）；
    // 真正的并发安全由 ActivateSession 内的 Lua 原子校验 + 写会话保证。
    deps_.routes->AsyncGet(req.player_id(),
        [this, reply_to, req_meta = meta, req](int code, const PlayerRoute& route) {
            SessionActivateResp resp;
            if (code != 0)
            {
                resp.set_code(2);
                resp.set_message("route lookup failed");
                Reply(reply_to, req_meta, resp);
                return;
            }
            if (route.player_id != req.player_id() || route.epoch != req.epoch() ||
                route.game_instance <= 0 || route.gate_addr.empty())
            {
                resp.set_code(1);
                resp.set_message("route mismatch");
                Reply(reply_to, req_meta, resp);
                return;
            }
            deps_.auth->ActivateSession(req.username(), req.player_id(), req.epoch(), req.token(),
                [this, reply_to, req_meta = std::move(req_meta)](const ActivateResult& r) {
                    SessionActivateResp out;
                    int32_t out_code = 0;
                    if (r.code == AuthCode::InvalidInput || r.code == AuthCode::RouteMismatch)
                        out_code = 1;
                    else if (r.code != AuthCode::Ok)
                        out_code = 2;
                    out.set_code(out_code);
                    out.set_message(r.message);
                    Reply(reply_to, req_meta, out);
                }, deps_.routes->Key(req.player_id()));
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
        gb::log::Warn(std::source_location::current(), "DbNatsHandlers: route set rejected: {}", err);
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
    // gateway 下线通知带 epoch：仅当花名册仍是这次会话写下的记录才删（内存 + Redis
    // 都做条件判断），避免旧连接延迟到达的删除误伤玩家重新登录后的新路由。
    // epoch == 0 兼容旧调用（如 login 选中死实例后的清理），无条件删除。
    const uint64_t epoch       = req.epoch();
    const uint64_t player_id   = req.player_id();
    const bool     table_removed =
        deps_.table ? deps_.table->Del(player_id, epoch) : false;
    deps_.routes->AsyncDel(player_id, epoch,
        [this, reply_to, req_meta = meta, player_id, epoch, table_removed](int code) {
            if (code == 0)
                gb::log::Debug(std::source_location::current(), "DbNatsHandlers: route del player={} epoch={} table_removed={}",
                          player_id, epoch, table_removed);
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
        [this, reply_to, req_meta = meta, req, player_id](int code, const PlayerRoute& existing) {
            // 新 epoch 必须大于 Redis 里现存路由的 epoch：owner 切换或进程刚重启时
            // 本片 RouteTable 可能为空，不传这个下限会签发回退/重复的代次。
            const uint64_t existing_epoch = code == 0 ? existing.epoch : 0;
            if (code == 0 && existing.epoch > 0 && !existing.subject.empty() &&
                existing.game_instance != req.exclude_game_instance())
            {
                // 落点粘性（尽量回到原 game），但**每次登录都分配新的会话代次**：
                // 旧连接迟到的下线通知 / route_del 携带旧 epoch，不能误删顶号后的新会话。
                const uint64_t new_epoch = deps_.table->NextEpoch(player_id, existing_epoch);
                auto resp = MakeRouteReply(0, "sticky");
                FillRouteReply(resp, existing);
                resp.set_epoch(new_epoch);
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
                gb::log::Warn(std::source_location::current(), "DbNatsHandlers: sync group ring failed: {}", err);
            auto picker = deps_.ring->Picker();
            if (!picker ||
                !picker->PickGame(req.player_id(), CandidateNodes(req.exclude_game_instance()),
                                  chosen, err))
            {
                gb::log::Warn(std::source_location::current(), "DbNatsHandlers: route pick failed: {}", err);
                Reply(reply_to, req_meta, MakeRouteReply(1, err));
                return;
            }
            auto resp = MakeRouteReply(0, "picked");
            resp.set_player_id(req.player_id());
            resp.set_group(chosen.group);
            resp.set_game_instance(chosen.instance);
            resp.set_subject(chosen.subject);
            resp.set_epoch(deps_.table->NextEpoch(req.player_id(), existing_epoch));
            Reply(reply_to, req_meta, resp);
        });
}

void DbNatsHandlers::OnSliceResolve(const gb::Meta& meta, const std::vector<uint8_t>& data,
                                    const std::string& reply_to)
{
    SliceResolveReq req;
    if (!Parse(data, req))
        return;
    if (req.slice_id() == 0 || req.scene_instance() <= 0 || req.kcp_addr().empty())
    {
        SliceResolveResp resp;
        resp.set_code(1);
        resp.set_message("invalid request");
        resp.set_slice_id(req.slice_id());
        Reply(reply_to, meta, resp);
        return;
    }
    if (!deps_.scenes)
    {
        SliceResolveResp resp;
        resp.set_code(2);
        resp.set_message("scene store unavailable");
        resp.set_slice_id(req.slice_id());
        Reply(reply_to, meta, resp);
        return;
    }
    const SceneCandidate candidate{req.scene_instance(), req.kcp_addr()};
    deps_.scenes->AsyncResolveSlice(
        req.slice_id(), candidate, req.epoch(),
        [this, reply_to, req_meta = meta](int code, const SliceRoute& route) {
            SliceResolveResp resp;
            resp.set_code(code == 0 ? 0 : 2);
            resp.set_message(code == 0 ? "ok" : "resolve failed");
            resp.set_slice_id(route.slice_id);
            resp.set_scene_instance(route.scene_instance);
            resp.set_kcp_addr(route.kcp_addr);
            resp.set_epoch(route.epoch);
            Reply(reply_to, req_meta, resp);
        });
}

void DbNatsHandlers::OnScenePresenceGet(const gb::Meta& meta,
                                        const std::vector<uint8_t>& data,
                                        const std::string& reply_to)
{
    ScenePresenceRequest req;
    if (!Parse(data, req))
        return;
    if (req.player_id() == 0)
    {
        Reply(reply_to, meta, MakePresenceReply(1, "player_id required"));
        return;
    }
    if (!deps_.scenes)
    {
        Reply(reply_to, meta, MakePresenceReply(2, "scene store unavailable"));
        return;
    }
    deps_.scenes->AsyncGetScene(
        req.player_id(),
        [this, reply_to, req_meta = meta](int code, const PlayerScene& scene) {
            if (code == 0)
            {
                auto resp = MakePresenceReply(0, "ok");
                FillPresenceReply(resp, scene);
                Reply(reply_to, req_meta, resp);
                return;
            }
            Reply(reply_to, req_meta,
                  MakePresenceReply(code == -3 ? 1 : 2,
                                    code == -3 ? "not found" : "redis error"));
        });
}

void DbNatsHandlers::OnScenePresenceBind(const gb::Meta& meta,
                                         const std::vector<uint8_t>& data,
                                         const std::string& reply_to)
{
    ScenePresenceRequest req;
    if (!Parse(data, req))
        return;
    if (req.player_id() == 0 || req.slice_id() == 0 || req.scene_instance() <= 0 ||
        req.kcp_addr().empty())
    {
        Reply(reply_to, meta, MakePresenceReply(1, "invalid request"));
        return;
    }
    if (!deps_.scenes)
    {
        Reply(reply_to, meta, MakePresenceReply(2, "scene store unavailable"));
        return;
    }
    PlayerScene scene;
    scene.player_id      = req.player_id();
    scene.slice_id       = req.slice_id();
    scene.scene_instance = req.scene_instance();
    scene.kcp_addr       = req.kcp_addr();
    deps_.scenes->AsyncBindScene(
        scene, [this, reply_to, req_meta = meta, scene](int code) {
            auto resp = MakePresenceReply(code == 0 ? 0 : 2,
                                          code == 0 ? "ok" : "redis error");
            if (code == 0)
                FillPresenceReply(resp, scene);
            Reply(reply_to, req_meta, resp);
        });
}

void DbNatsHandlers::OnScenePresenceUnbind(const gb::Meta& meta,
                                           const std::vector<uint8_t>& data,
                                           const std::string& reply_to)
{
    ScenePresenceRequest req;
    if (!Parse(data, req))
        return;
    if (req.player_id() == 0 || req.slice_id() == 0 || req.scene_instance() <= 0)
    {
        Reply(reply_to, meta, MakePresenceReply(1, "invalid request"));
        return;
    }
    if (!deps_.scenes)
    {
        Reply(reply_to, meta, MakePresenceReply(2, "scene store unavailable"));
        return;
    }
    deps_.scenes->AsyncUnbindScene(
        req.player_id(), req.scene_instance(), req.slice_id(),
        [this, reply_to, req_meta = meta](int code) {
            Reply(reply_to, req_meta,
                  MakePresenceReply(code == 0 ? 0 : 2, code == 0 ? "ok" : "redis error"));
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
