// ============================================================================
// cpp_services/server/game/core/route/route.cpp — route.set 目标选择与重试实现
// 归属 gb.server.game.core（模块实现单元）；不访问网络，所有尝试经 IRouteSetSender。
// ============================================================================
module;
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <source_location>
#include <string>
#include <utility>
#include <vector>
module gb.server.game.core;
import gb.base.log;
import gb.contracts;
namespace gb::game
{

namespace
{

constexpr const char* kDbService   = "db";
constexpr const char* kDbReqAction = "req";

/// 一次 route.set 的候选尝试状态；回调可能晚于 SendRouteSet 返回，故用 shared_ptr 持有。
struct AttemptState : std::enable_shared_from_this<AttemptState>
{
    std::shared_ptr<IRouteSetSender> sender;
    uint64_t                         player_id{0};
    std::vector<uint8_t>             payload;
    RouteTargets                     targets;
    std::function<void(int)>         done;
    std::chrono::steady_clock::time_point deadline;
    std::size_t                      next_index{0};
    int                              last_error{0};
    bool                             finished{false};

    void Finish(int code)
    {
        if (finished)
            return;
        finished = true;
        auto callback = std::move(done);
        if (callback)
            callback(code);
    }

    std::chrono::milliseconds NextTimeout() const
    {
        const auto now  = std::chrono::steady_clock::now();
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
        if (left.count() <= 0)
            return std::chrono::milliseconds{0};
        const std::size_t remaining = targets.subjects.size() - next_index;
        if (remaining <= 1)
            return left;
        // 剩余预算平均分给剩余候选，保证最后一个候选能用完剩余时间。
        auto slice = std::chrono::milliseconds{left.count() / static_cast<int64_t>(remaining)};
        if (slice.count() < 1)
            slice = std::chrono::milliseconds{1};
        return slice;
    }

    void Next()
    {
        if (finished)
            return;
        if (!sender || next_index >= targets.subjects.size())
        {
            Finish(last_error != 0 ? last_error : kRouteSetNotAttempted);
            return;
        }
        const auto timeout = NextTimeout();
        if (timeout.count() <= 0)
        {
            gb::log::Warn(std::source_location::current(),
                          "SendRouteSet: budget exhausted player={} attempts={}/{} last_error={}",
                          player_id, next_index, targets.subjects.size(), last_error);
            Finish(last_error != 0 ? last_error : kRouteSetNotAttempted);
            return;
        }

        const std::string subject       = targets.subjects[next_index];
        const std::size_t attempt_index = next_index;
        ++next_index;
        auto self = shared_from_this();
        sender->Send(subject, player_id, payload, timeout,
            [self, subject, attempt_index](int error, int route_code, const std::string& message) {
                if (self->finished)
                    return;
                if (error != 0)
                {
                    self->last_error = error;
                    gb::log::Warn(std::source_location::current(),
                                  "SendRouteSet: route.set to {} failed player={} error={} attempt={}/{}",
                                  subject, self->player_id, error, attempt_index + 1,
                                  self->targets.subjects.size());
                    self->Next();
                    return;
                }
                if (route_code != 0)
                {
                    // db 的业务拒绝（如 epoch/花名册校验失败）：原样返回，不换候选绕过校验。
                    gb::log::Warn(std::source_location::current(),
                                  "SendRouteSet: db rejected route.set player={} subject={} code={} msg={}",
                                  self->player_id, subject, route_code, message);
                }
                self->Finish(route_code);
            });
    }
};

} // namespace

RouteTargets BuildRouteSetTargets(uint64_t player_id, const std::vector<int>& db_instances)
{
    RouteTargets targets;
    const auto   owners = gb::contracts::RankDbOwners(player_id, db_instances);
    targets.subjects.reserve(owners.size());
    for (const int instance : owners)
    {
        std::string subject = gb::nats::Instance(kDbService, kDbReqAction, instance);
        if (!subject.empty())
            targets.subjects.push_back(std::move(subject));
    }
    if (targets.subjects.empty())
    {
        // 目录不可用/无合法实例：保持旧行为回退到任意实例 db.req，由调用方打告警。
        targets.subjects.push_back(gb::nats::Any(kDbService, kDbReqAction));
        targets.fallback = true;
    }
    return targets;
}

void SendRouteSet(std::shared_ptr<IRouteSetSender> sender,
                  uint64_t                          player_id,
                  std::vector<uint8_t>              payload,
                  RouteTargets                      targets,
                  std::function<void(int)>          done,
                  std::chrono::milliseconds         timeout)
{
    if (!done)
        return;
    if (!sender || targets.subjects.empty())
    {
        done(kRouteSetNotAttempted);
        return;
    }
    auto state         = std::make_shared<AttemptState>();
    state->sender      = std::move(sender);
    state->player_id   = player_id;
    state->payload     = std::move(payload);
    state->targets     = std::move(targets);
    state->done        = std::move(done);
    state->deadline    = std::chrono::steady_clock::now() + timeout;
    state->Next();
}

} // namespace gb::game
