#pragma once
// ============================================================================
// common/middleware/etcd/slice_directory.h — /gb/slices/ 的片归属契约与内存快照
//
// 与 service_registry.h（/gb/services/ 的值契约）、service_directory.h（服务快照）
// 同族：定义 etcd 上这份数据的键格式、JSON 值结构和纯逻辑快照，供跨进程共用；
// 真正连 etcd 做 watch / put 的是同目录的 slice_catalog.*。
//
// 片（Slice）是场景的聚合根：大世界区域、副本、房间、一场对局都各是一片，
// 客户端带上自己的片 ID（房间 ID / 区域 ID / 副本 ID）请求进入，
// 服务器按片归属表查出托管该片的 scene 实例与 KCP 地址。
//
// 与 Worker 分片（common/worker/sharding.h 的 shard）严格区分：
//   - Slice：业务片，全局唯一 slice_id，一个 scene 进程可托管任意多个片；
//   - shard：进程内逻辑 Worker 槽位，同片玩家同线程；
//   - 「片 ID → Worker」的实例内映射是 scene 进程专属状态，见
//     server/scene_server/slice_worker_table.h，不放在公共层。
//
// 本文件是纯逻辑（片 ID 编解码、归属记录 JSON、内存快照），不碰 etcd / 网络，
// 便于单测。
// ============================================================================
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

/// 片归属记录（etcd /gb/slices/<slice_id> 的值）。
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

/// 片类型（与 res/proto/msg.proto 的 EnterSceneReq.slice_type 一致）。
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

/// 片归属内存快照：接收 etcd 前缀 watch 的 put/delete 事件。
/// 单线程调用（由发起 watch 的 Worker 帧循环驱动），无锁、纯逻辑、可单测。
class SliceDirectory
{
public:
    static constexpr const char* kKeyPrefix = "/gb/slices/";

    /// 十进制片 ID 作键，日志与 etcdctl 里都直观可读。
    static std::string Key(uint64_t slice_id);
    /// 从键反解片 ID；非法或前缀不符返回 0。
    static uint64_t    SliceIdFromKey(const std::string& key);

    static bool Encode(const SliceRoute& in, std::string& out);
    static bool Decode(const std::string& json, SliceRoute& out);

    void ApplyPut(const std::string& key, const std::string& value);
    void ApplyDelete(const std::string& key);
    void Clear();

    /// 查片归属；未登记返回 nullptr。
    const SliceRoute* Lookup(uint64_t slice_id) const;
    size_t            Size() const { return routes_.size(); }
    const std::unordered_map<uint64_t, SliceRoute>& All() const { return routes_; }

    /// 首次分配：按 slice_id 固定取模选一台在线 scene，实例增减不改动已登记归属。
    /// 返回候选下标，候选为空返回 -1。
    static int  PickIndex(uint64_t slice_id, const std::vector<SceneCandidate>& candidates);
    /// 从候选里取指定下标的实例；越界返回空指针。
    static const SceneCandidate* At(const std::vector<SceneCandidate>& candidates, int index);

private:
    std::unordered_map<uint64_t, SliceRoute> routes_;
};

} // namespace gb
