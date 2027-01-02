module;
#include <source_location>
#include "auth/auth.pb.h"
#include "route/route.pb.h"
#include "scene/scene.pb.h"
#include <chrono>
#include <utility>
#include <vector>

#include <string>
#include <cstdint>
#include <asio.hpp>
#include <asio/error.hpp>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <google/protobuf/message.h>
#include <functional>
#include <memory>
module gb.server.game.app;
import gb.base.log;
import gb.base.metrics;
import gb.contracts;
import gb.middleware.etcd;
import gb.middleware.nats;
import gb.middleware.redis;
import gb.net.io;
import gb.runtime.app;
import gb.runtime.worker;
import gb.server.game.core;
namespace gb::game
{

namespace
{

gb::Meta MakeRequestMeta(uint64_t player_id, uint32_t type)
{
    gb::Meta meta;
    meta.mode           = gb::MsgMode::Request;
    meta.user_unique_id = player_id;
    meta.type           = type;
    return meta;
}

std::vector<uint8_t> Serialize(const google::protobuf::Message& msg)
{
    std::string out;
    if (!msg.SerializeToString(&out))
        return {};
    return {out.begin(), out.end()};
}

} // namespace

std::vector<std::string> EtcdGatewayDirectory::GatewayAddrs() const
{
    if (!directory_)
        return {};
    const auto gateways = directory_->Instances("gateway", group_);
    const auto addrs    = gb::game::GatewayAddrs(gateways);
    return addrs;
}

void NatsPlayerLoader::Load(uint64_t player_id, const std::string& username, Done done)
{
    if (!done)
        return;

    PlayerLoadReq req;
    req.set_player_id(player_id);
    req.set_username(username);
    auto data = Serialize(req);
    if (data.empty())
    {
        done(NatsError::RequestFailed, {});
        return;
    }

    NatsManager::Instance()->AsyncRequest(
        nats::Any("db", "req"), MakeRequestMeta(player_id, gb::MT_Player_Load), data,
        [done = std::move(done)](int err, std::vector<uint8_t> body) {
            if (err != NatsError::OK)
            {
                done(err, {});
                return;
            }
            PlayerLoadResp resp;
            if (!resp.ParseFromArray(body.data(), static_cast<int>(body.size())))
            {
                done(NatsError::RequestFailed, {});
                return;
            }
            done(resp.code(), ToPlayerLoadData(resp));
        });
}

void NatsRouteSetSender::Send(const std::string& subject, uint64_t player_id,
                              const std::vector<uint8_t>& payload,
                              std::chrono::milliseconds timeout, Done done)
{
    if (!done)
        return;
    if (payload.empty())
    {
        done(NatsError::RequestFailed, 0, "serialize failed");
        return;
    }
    NatsManager::Instance()->AsyncRequest(
        subject, MakeRequestMeta(player_id, gb::MT_Route_Set), payload,
        [done = std::move(done)](int err, std::vector<uint8_t> body) {
            if (err != NatsError::OK)
            {
                done(err, 0, {});
                return;
            }
            RouteReply resp;
            if (!resp.ParseFromArray(body.data(), static_cast<int>(body.size())))
            {
                done(NatsError::RequestFailed, 0, "bad response");
                return;
            }
            done(0, resp.code(), resp.message());
        },
        timeout);
}

void NatsRouteReporter::Report(const GamePlayer& player, Done done)
{
    if (!done)
        return;
    // 同一条 route.set 载荷在候选重试间保持不变，只更换目标 subject 与超时预算。
    RouteRequest req = BuildRouteRequest(player, game_subject_);
    auto data = Serialize(req);
    if (data.empty())
    {
        done(NatsError::RequestFailed);
        return;
    }

    std::vector<int> db_instances;
    if (db_directory_)
    {
        const auto dbs = db_directory_->Instances("db");
        db_instances.reserve(dbs.size());
        for (const auto& inst : dbs)
        {
            if (inst.instance > 0)
                db_instances.push_back(inst.instance);
        }
    }
    RouteTargets targets = BuildRouteSetTargets(player.player_id, db_instances);
    if (targets.fallback)
    {
        gb::log::Warn(std::source_location::current(),
                 "NatsRouteReporter: db directory empty/unavailable, fallback to {} for player={}",
                 nats::Any("db", "req"), player.player_id);
    }
    SendRouteSet(sender_, player.player_id, std::move(data), std::move(targets), std::move(done));
}

void NatsSliceResolver::Resolve(uint64_t slice_id, const SceneCandidate& target,
                                uint64_t epoch, Done done)
{
    if (!done)
        return;
    SliceResolveReq req;
    req.set_slice_id(slice_id);
    req.set_scene_instance(target.instance);
    req.set_kcp_addr(target.kcp_addr);
    req.set_epoch(epoch);
    auto data = Serialize(req);
    if (data.empty())
    {
        done(-1, {}, "serialize failed");
        return;
    }
    NatsManager::Instance()->AsyncRequest(
        nats::Any("db", "req"), MakeRequestMeta(0, gb::MT_Slice_Resolve), data,
        [done = std::move(done)](int err, std::vector<uint8_t> body) {
            if (err != NatsError::OK)
            {
                done(-1, {}, "db request failed");
                return;
            }
            SliceResolveResp resp;
            if (!resp.ParseFromArray(body.data(), static_cast<int>(body.size())))
            {
                done(-1, {}, "bad response");
                return;
            }
            SliceRoute route;
            route.slice_id       = resp.slice_id();
            route.scene_instance = resp.scene_instance();
            route.kcp_addr       = resp.kcp_addr();
            route.epoch          = resp.epoch();
            if (resp.code() != 0 || route.slice_id == 0 || route.scene_instance <= 0 ||
                route.kcp_addr.empty())
            {
                const int code = resp.code() != 0 ? resp.code() : -1;
                done(code, {}, resp.message().empty() ? "resolve failed" : resp.message());
                return;
            }
            done(0, route, resp.message());
        });
}

bool EtcdLoadReporter::Report(std::string& err)
{
    if (!registry_ || !registry_->Started() || !load_)
    {
        err = "etcd load reporter not ready";
        return false;
    }
    const int load = static_cast<int>(load_());
    // 负载没变化就不写 etcd，避免 keepalive 期间无意义的 put 风暴。
    if (load == last_reported_)
        return true;
    if (!registry_->UpdateLoad(load, capacity_, err))
        return false;
    last_reported_ = load;
    gb::log::Info(std::source_location::current(), "EtcdLoadReporter: load={} capacity={}", load, capacity_);
    return true;
}

} // namespace gb::game
