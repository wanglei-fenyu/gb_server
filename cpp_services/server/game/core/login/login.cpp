module;

#include <source_location>
#include <string>
#include <utility>
#include <asio.hpp>
#include <asio/error.hpp>
#include <atomic>
#include <cstdint>
#include <map>
#include <vector>
#include <functional>
#include <memory>
module gb.server.game.core;
import gb.base.log;
import gb.middleware.etcd;
namespace gb::game
{

namespace
{
constexpr const char* kMsgOk          = "ok";
constexpr const char* kMsgBadRequest  = "bad login request";
constexpr const char* kMsgNoGateway  = "no gateway in this group";
constexpr const char* kMsgLoadFailed = "player data load failed";
constexpr const char* kMsgStaleEpoch = "stale epoch rejected";
constexpr const char* kMsgRouteFailed = "player route report failed";
} // namespace

const char* LoginCodeName(int code)
{
    switch (code)
    {
        case kLoginOk:          return kMsgOk;
        case kLoginBadRequest:  return kMsgBadRequest;
        case kLoginNoGateway:   return kMsgNoGateway;
        case kLoginLoadFailed:  return kMsgLoadFailed;
        case kLoginStaleEpoch:  return kMsgStaleEpoch;
        case kLoginRouteFailed: return kMsgRouteFailed;
        default:                return "unknown login error";
    }
}

GameLoginService::GameLoginService(LoginServiceDeps deps) : deps_(std::move(deps)) {}

LoginReply GameLoginService::Fail(int code)
{
    LoginReply r;
    r.code    = code;
    r.message = LoginCodeName(code);
    return r;
}

LoginReply GameLoginService::Ok(const GamePlayer& p)
{
    LoginReply r;
    r.code          = kLoginOk;
    r.message       = kMsgOk;
    r.player_id     = p.player_id;
    r.gate_addr     = p.gate_addr;
    r.group         = p.group;
    r.game_instance = p.game_instance;
    r.epoch        = p.epoch;
    return r;
}

void GameLoginService::Login(const LoginRequest& req, Done done)
{
    if (!done)
        return;

    // ① 请求校验：player_id / username / epoch 是选址方签发的凭据。
    if (req.player_id == 0 || req.username.empty() || req.token.empty() || req.epoch == 0 ||
        !deps_.players || !deps_.selector || !deps_.loader || !deps_.reporter || !deps_.gates)
    {
        done(Fail(kLoginBadRequest));
        return;
    }

    // ② 选同组 gate —— 必须和加载玩家数据的 game 属于同一组。
    // 每次登录实时读目录：gate 扩缩容 / 下线后立即生效，无需重启 game。
    const std::string gate_addr = deps_.selector->Select(deps_.gates->GatewayAddrs());
    if (gate_addr.empty())
    {
        done(Fail(kLoginNoGateway));
        return;
    }

    // ③ 向 db 加载玩家数据（本次只跑通流程，game 侧不查库）。
    deps_.loader->Load(req.player_id, req.username,
        [this, req, gate_addr, done](int code, const PlayerLoadData& data) {
            if (code != 0)
            {
                gb::log::Warn(std::source_location::current(), "GameLoginService: load failed player={} code={}", req.player_id, code);
                done(Fail(kLoginLoadFailed));
                return;
            }

            GamePlayer p;
            p.player_id     = req.player_id;
            p.username      = data.username.empty() ? req.username : data.username;
            p.level         = data.level > 0 ? data.level : 1;
            p.exp           = data.exp;
            p.epoch         = req.epoch;
            p.group         = deps_.group;
            p.game_instance = deps_.game_instance;
            p.gate_addr     = gate_addr;
            p.token         = req.token;

            // ④ 记录玩家（拒绝旧 epoch，避免顶号后旧消息复活玩家）。
            std::string err;
            if (!deps_.players->Add(p, err))
            {
                gb::log::Warn(std::source_location::current(), "GameLoginService: player table rejected player={}: {}",
                         req.player_id, err);
                done(Fail(kLoginStaleEpoch));
                return;
            }

            // ⑤ 写共享花名册；失败回滚玩家表，避免出现「玩家在 game 里但路由不到」。
            // 回滚按 epoch 精确匹配：等待上报结果期间可能已有更新的登录 epoch 覆盖该玩家，
            // 旧登录的回滚不得删掉新会话，此时按 stale 失败返回。
            deps_.reporter->Report(p,
                [this, p, done](int route_code) {
                    if (route_code != 0)
                    {
                        if (!deps_.players->RemoveIfEpoch(p.player_id, p.epoch))
                        {
                            gb::log::Warn(std::source_location::current(),
                                     "GameLoginService: route report failed player={} epoch={} code={}; rollback skipped (newer epoch or removed)",
                                     p.player_id, p.epoch, route_code);
                            done(Fail(kLoginStaleEpoch));
                            return;
                        }
                        gb::log::Warn(std::source_location::current(), "GameLoginService: route report failed player={} code={}",
                                 p.player_id, route_code);
                        done(Fail(kLoginRouteFailed));
                        return;
                    }
                    gb::log::Info(std::source_location::current(), "GameLoginService: player={} group={} game={} gate={} epoch={}",
                             p.player_id, p.group, p.game_instance, p.gate_addr, p.epoch);
                    done(Ok(p));
                });
        });
}

} // namespace gb::game
