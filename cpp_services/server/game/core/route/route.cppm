// ============================================================================
// gb.server.game.core : route — route.set 的 db 所有权目标选择与失败重试
// ============================================================================
module;
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

export module gb.server.game.core : route;
import gb.contracts;
export {
// ============================================================================
// server/game/core/route/route.cppm — route.set 定向目标与重试规则（纯逻辑，无 IO）
//
// 规则（db_owner 契约）：在线 db 实例按 RankDbOwners 排名，route.set 只发给当前 owner；
// 只有在目录为空/没有合法实例时才回退到任意实例 db.req（调用方负责告警）。
// 请求失败按排名尝试下一个候选；db 明确返回的业务拒绝不重试，避免绕过 epoch 等校验。
// 实际网络发送由 IRouteSetSender 注入（app 层的 NATS 实现 / 单测 fake）。
// ============================================================================

namespace gb::game
{

/// route.set 多候选重试共享的总超时预算。
inline constexpr std::chrono::milliseconds kRouteSetTimeout{5000};

/// 没有发起任何尝试（sender/targets 为空或总预算耗尽）时的结果码（非 0 即失败）。
inline constexpr int kRouteSetNotAttempted = -1;

/// route.set 发送目标：subjects 为按优先级排列的逻辑 subject。
/// fallback=true 表示 db 目录为空/无合法实例，退化为任意实例 db.req。
struct RouteTargets
{
    std::vector<std::string> subjects;
    bool                     fallback{false};
};

/// 由 db 实例号列表计算 route.set 目标（owner 排名 + 定向 subject；空则回退 db.req）。
RouteTargets BuildRouteSetTargets(uint64_t player_id, const std::vector<int>& db_instances);

/// route.set 单次发送抽象（app 层 NATS 实现；单测用 fake 控制失败/成功顺序）。
class IRouteSetSender
{
public:
    /// error != 0：传输/响应解析失败（可换候选重试）；
    /// error == 0：收到 db 的 RouteReply，route_code 是业务码（0 成功；非 0 不重试）。
    using Done = std::function<void(int error, int route_code, const std::string& message)>;
    virtual ~IRouteSetSender() = default;

    /// 同一份 payload 原样发往 subject；timeout 是本次尝试可用的超时预算。
    virtual void Send(const std::string&             subject,
                      uint64_t                       player_id,
                      const std::vector<uint8_t>&   payload,
                      std::chrono::milliseconds      timeout,
                      Done                           done) = 0;
};

/// 按 targets.subjects 顺序尝试：传输失败且还有候选时按剩余预算换下一个；
/// 收到 db 业务码立即结束。done 恰好调用一次；成功/业务失败为 route_code，耗尽为最后错误码。
void SendRouteSet(std::shared_ptr<IRouteSetSender> sender,
                  uint64_t                          player_id,
                  std::vector<uint8_t>              payload,
                  RouteTargets                      targets,
                  std::function<void(int)>          done,
                  std::chrono::milliseconds         timeout = kRouteSetTimeout);

} // namespace gb::game
}
