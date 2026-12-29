// ============================================================================
// gb.server.game.app : types — ISliceResolver 切片解析接口
// ============================================================================
module;
#include <cstdint>
#include <functional>
#include <string>
class PlayerLoginResp;
class ClientMessage;
class PlayerOfflineNotify;
class EnterSceneReq;
class EnterSceneResp;
class PlayerDataGetReq;
class PlayerDataGetResp;
class PlayerDataSetReq;
class PlayerDataSetResp;

export module gb.server.game.app : types;
import gb.base.metrics;
import gb.contracts;
import gb.middleware.etcd;
import gb.middleware.redis;
import gb.net.io;
import gb.runtime.app;
import gb.runtime.worker;
import gb.server.game.core;
export {
// ============================================================================
// server/game/app/types/game_app-types.cppm — 片归属解析接口
//
// 纯业务编排（GameTcpHandlers）只依赖本接口；具体经 db.req / slice.resolve
// 让 db 读写 Redis <cluster>:slices 的实现放在 game_nats_client（NatsSliceResolver）。
// 不做本地快照、不订 pub/sub：每次进入场景现查一次权威归属。
// ============================================================================


namespace gb::game
{

class ISliceResolver
{
public:
    /// code=0 成功并填 route；失败时 message 为原因。
    using Done = std::function<void(int code, const SliceRoute& route,
                                    const std::string& message)>;
    virtual ~ISliceResolver() = default;

    /// 解析片归属：已登记返回 Redis 权威记录；未登记时以 target 首次登记。
    virtual void Resolve(uint64_t slice_id, const SceneCandidate& target, uint64_t epoch,
                         Done done) = 0;
};

} // namespace gb::game
} // export
