#include "game_nats_handlers.h"

#include "game_protocol.h"
#include "protobuf/msg.pb.h"

#include "log/log.h"
#include "middleware/nats/nats_manager.h"

namespace gb::game
{

void GameNatsHandlers::Register()
{
    const std::string subject = Subject();
    NatsManager::Instance()->Subscribe(subject,
        [this](const Meta& m, const std::vector<uint8_t>& d, const std::string& r) {
            OnPlayerLogin(m, d, r);
        });
    LOG_INFO("GameNatsHandlers: subscribed {}", subject);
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
        LOG_WARN("GameNatsHandlers: bad PlayerLoginReq on {}", Subject());
        return;
    }
    if (!deps_.login)
    {
        LOG_ERROR("GameNatsHandlers: login service not injected");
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
