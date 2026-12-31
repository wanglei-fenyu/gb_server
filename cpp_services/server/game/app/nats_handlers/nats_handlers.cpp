module;
#include <source_location>
#include "player/player_login.pb.h"

#include <string>
#include <vector>
#include <cstdint>
#include <cstddef>
#include <asio.hpp>
#include <asio/error.hpp>
#include <functional>
#include <memory>
#include <utility>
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

void GameNatsHandlers::Register()
{
    const std::string subject      = Subject();
    const size_t      worker_index = WorkerManager::Instance()->CurrentWorkerIndex();
    // 进程级分片订阅：同实例只建立一条 NATS 订阅，消息按登录请求里的 player_id
    // 投递到对应分片 Worker（与 TCP 消息的 meta.user_unique_id % N 保持同一分片）。
    NatsManager::Instance()->RegisterShardSlot(
        subject, {}, worker_index,
        [](const Meta& meta, const std::vector<uint8_t>& data) -> uint64_t {
            PlayerLoginReq req;
            if (req.ParseFromArray(data.data(), static_cast<int>(data.size())) &&
                req.player_id() != 0)
                return req.player_id();
            return meta.user_unique_id;
        },
        [this](const Meta& m, const std::vector<uint8_t>& d, const std::string& r) {
            OnPlayerLogin(m, d, r);
        });
    gb::log::Info(std::source_location::current(), "GameNatsHandlers: sharded slot {} registered for {}", worker_index, subject);
}

std::string GameNatsHandlers::Subject() const
{
    return PlayerLoginSubject(deps_.group, deps_.instance);
}

gb::Meta GameNatsHandlers::ResponseMeta(const gb::Meta& req)
{
    gb::Meta r;
    r.mode           = gb::MsgMode::Response;
    r.user_unique_id = req.user_unique_id;
    r.type           = req.type;
    r.method         = req.method;
    r.sequence       = req.sequence;
    return r;
}

void GameNatsHandlers::Reply(const std::string& reply_to, const gb::Meta& req,
                            const PlayerLoginResp& resp)
{
    if (reply_to.empty())
        return;
    NatsManager::Instance()->Reply(reply_to, ResponseMeta(req), resp);
}

void GameNatsHandlers::OnPlayerLogin(const gb::Meta& meta,
                                    const std::vector<uint8_t>& data,
                                    const std::string& reply_to)
{
    PlayerLoginReq req;
    if (!req.ParseFromArray(data.data(), static_cast<int>(data.size())))
    {
        gb::log::Warn(std::source_location::current(), "GameNatsHandlers: bad PlayerLoginReq on {}", Subject());
        return;
    }
    if (!deps_.login)
    {
        gb::log::Error(std::source_location::current(), "GameNatsHandlers: login service not injected");
        return;
    }

    deps_.login->Login(ToLoginRequest(req),
        [this, reply_to, req_meta = meta](const LoginReply& reply) {
            PlayerLoginResp resp;
            FromLoginReply(resp, reply);
            Reply(reply_to, req_meta, resp);
        });
}

} // namespace gb::game
