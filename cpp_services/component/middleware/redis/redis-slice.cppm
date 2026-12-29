// ============================================================================
// gb.middleware.redis : slice — 片归属契约（SliceRoute/SliceType/SliceId/SliceDirectory）
// ============================================================================
module;
#include <cstdint>
#include <string>
#include <vector>

export module gb.middleware.redis : slice;
import gb.base.define;
import gb.base.log;
import gb.net.base;
export {
// ============================================================================
// cpp_services/component/middleware/redis/redis-slice.cppm — 片归属契约（纯逻辑，无缓存）
//
// 归属表存在 Redis 单个 hash `<cluster>:slices`：field 是十进制 slice_id，value 是
// SliceRoute JSON。读写都只经 db 代理完成（game 发逻辑主题 db.req / slice.resolve，
// db 在一条 Lua 里 HSETNX 首次登记并直接返回权威归属），不再发 pub/sub 通知，
// 也不在 game 侧维护本地快照——每次进场景/切图现查一次，见 server/db/core/scene_store/db_core-scene_store.cppm。
//
// 本文件只放跨服务共用的纯逻辑（片 ID 位域、field 编解码、归属记录 JSON、
// 首次分配候选取模），不碰 Redis/网络，便于单测。
//
// 片（Slice）是场景的聚合根：大世界区域、副本、房间、一场对局都各是一片，
// 客户端带上自己的片 ID（房间 ID / 区域 ID / 副本 ID）请求进入，
// 服务器按片归属表查出托管该片的 scene 实例与 KCP 地址。
//
// 与 Worker 分片（common/worker/sharding.h 的 shard）严格区分：
//   - Slice：业务片，全局唯一 slice_id，一个 scene 进程可托管任意多个片；
//   - shard：进程内逻辑 Worker 槽位，同片玩家同线程；
//   - 「片 ID → Worker」的实例内映射是 scene 进程专属状态，见
//     server/scene/core/slice_worker/scene_core-slice_worker.cppm，不放在公共层。
// ============================================================================

/// 片归属记录（Redis hash `<cluster>:slices` 某个 field 的值）。
/// glaze 反射要求全局命名空间 + 外部链接，与 GbServiceInstance 一致。
struct SliceRoute
{
    uint64_t    slice_id{0};
    int         scene_instance{0};
    std::string kcp_addr;
    uint64_t    epoch{0};
};

namespace gb
{

/// 片类型（与 resource/proto/msg.proto 的 EnterSceneReq.slice_type 一致）。
enum class SliceType : uint32_t
{
    Unknown     = 0,
    WorldRegion = 1, ///< 大世界的一个区域
    Dungeon     = 2, ///< 副本
    Room        = 3, ///< 房间
    Match       = 4, ///< 一场对局
};

/// 片 ID 位域：高 8b 类型 | 中 20b 玩法/世界 | 低 36b 区域坐标或实例号。
/// 只是编码建议，服务器不强制客户端按此生成；寻址一律按完整 slice_id 查归属表。
struct SliceId
{
    static constexpr int      kTypeBits  = 8;
    static constexpr int      kScopeBits = 20;
    static constexpr int      kLocalBits = 36;
    static constexpr uint64_t kScopeMask = (uint64_t{1} << kScopeBits) - 1;
    static constexpr uint64_t kLocalMask = (uint64_t{1} << kLocalBits) - 1;

    static uint64_t  Compose(SliceType type, uint64_t scope, uint64_t local);
    static SliceType TypeOf(uint64_t id);
    static uint64_t  ScopeOf(uint64_t id);
    static uint64_t  LocalOf(uint64_t id);
    /// 0 保留给「尚未进入任何片」；类型未知但 ID 非零也允许（外部 ID 体系直接透传）。
    static bool      IsValid(uint64_t id) { return id != 0; }
    static bool      IsKnownType(uint32_t type);
};

/// 一台可托管片的在线 scene 实例（由服务目录筛出带 KCP 地址的 scene）。
struct SceneCandidate
{
    int         instance{0};
    std::string kcp_addr;
};

class SliceDirectory
{
public:
    /// 全部片归属共用的 Redis hash 键：`<cluster>:slices`（db 侧经 SceneStore 读写）。
    static std::string HashKey(const std::string& cluster);

    /// 十进制片 ID 作 hash field，日志与 redis-cli 里都直观可读。
    static std::string Field(uint64_t slice_id);
    /// 从 field 反解片 ID；非法或 0 返回 0。
    static uint64_t    SliceIdFromField(const std::string& field);

    static bool Encode(const SliceRoute& in, std::string& out);
    static bool Decode(const std::string& json, SliceRoute& out);

    /// 首次分配：按 slice_id 固定取模选一台在线 scene，实例增减不改动已登记归属。
    /// 返回候选下标，候选为空返回 -1。
    static int  PickIndex(uint64_t slice_id, const std::vector<SceneCandidate>& candidates);
    /// 从候选里取指定下标的实例；越界返回空指针。
    static const SceneCandidate* At(const std::vector<SceneCandidate>& candidates, int index);
};

} // namespace gb
} // export
