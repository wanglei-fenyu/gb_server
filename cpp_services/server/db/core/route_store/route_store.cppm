// ============================================================================
// gb.server.db.core : route_store — PlayerRoute 编解码与 RouteTable/RouteStore
// ============================================================================
module;
#include <cstddef>
#include <cstdint>
#include <string>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <utility>

export module gb.server.db.core : route_store;
import gb.base.metrics;
import gb.base.misc;
import gb.middleware.etcd;
import gb.middleware.postgres;
import gb.middleware.redis;
import gb.net.base;
export {
// ============================================================================
// server/db/core/route_store/route_store.cppm — 玩家路由花名册（Redis 权威 + 内存视图）
//
// Redis：<cluster>:player_route:<player_id> → PlayerRoute JSON（SETEX；主清理是玩家下线时
//        gateway 发的 MT_Route_Del（带 epoch 条件删除），TTL 只作删除丢失时的兜底）
// 纯逻辑：RouteTable 维护内存视图与 epoch 递增；可独立单测，不碰网络。
// epoch 布局：高 56 位为 Unix 毫秒，低 8 位为 db 实例号（1..100），跨实例无需 CAS。
// ============================================================================


// glaze 反射要求外部链接
struct GbPlayerRoute
{
    uint64_t    player_id{0};
    std::string username;
    int         group{0};
    int         game_instance{0};
    std::string gate_addr;
    uint64_t    epoch{0};
    std::string subject;
};

namespace gb::db
{

using PlayerRoute = ::GbPlayerRoute;

bool EncodeRoute(const PlayerRoute& route, std::string& out);
bool DecodeRoute(const std::string& json, PlayerRoute& out);

struct RouteOptions
{
    /// 路由键前缀，由 db 按集群生成：`<cluster>:player_route:`
    std::string key_prefix;
    /// 兜底 TTL（秒）：默认 7 天，远大于会话时长；正常下线会立即删除路由。
    int         ttl_sec{604800};
};

/// 内存视图：只做增删查与 epoch 递增，供选址与单测使用。
/// 每片独占一份 RouteTable；加内部互斥是因为 Redis 异步回调可能落在 IO 线程，
/// 与分片 Worker 线程对同一片表的读写并发。
/// 纯 owner 路由：同一玩家的 route.* 经 rendezvous hash 落到单个 db 实例并串行处理，
/// 因此 Set 的本地 epoch 单调检查只约束本实例内存视图（旧 epoch 覆盖被拒）；
/// 跨实例/重启的权威下限由 OnRoutePick 读 Redis 现存路由并传给 NextEpoch(min_epoch)
/// 保证，不引入 Redis CAS。
class RouteTable
{
public:
    /// db_instance_id 为本 db 进程实例号（config 校验 1..100），写入 epoch 低 8 位；
    /// 不同 db 实例在同一毫秒签发的 epoch 因此不会相同（无需 Redis CAS）。
    explicit RouteTable(int db_instance_id);
    /// 当前实例号（低 8 位）。
    uint8_t     InstanceId() const { return instance_id_; }
    bool        Set(const PlayerRoute& route, std::string& err);
    /// 删除：epoch==0 无条件删（兼容旧调用）；epoch!=0 仅当现存路由 epoch 一致才删，
    /// 旧会话延迟到达的下线通知不会误删玩家重新登录后写入的新路由。
    bool        Del(uint64_t player_id, uint64_t epoch = 0);
    /// 返回路由副本；未命中返回 nullopt（避免解锁后返回内部元素指针）。
    std::optional<PlayerRoute> Get(uint64_t player_id) const;
    /// 签发新 epoch：`(unix_ms << 8) | (db_instance_id & 0xFF)`（见 kEpochInstanceBits）。
    /// 保证严格大于本进程此前签发的值、本地该玩家现存路由 epoch 与 min_epoch
    /// （OnRoutePick 传入 Redis 里读到的现存路由 epoch，使 owner 切换/进程重启后
    /// 仍不重复、不回退）；删除路由/Clear 不回退。只维护进程级计数，不保存每玩家状态。
    /// min_epoch=0 表示无额外下限（兼容旧调用）。
    uint64_t    NextEpoch(uint64_t player_id, uint64_t min_epoch = 0) const;
    std::size_t Size() const;
    void        Clear();

private:
    mutable std::mutex              mutex_;
    std::map<uint64_t, PlayerRoute> routes_;
    uint8_t                         instance_id_{0};
};

/// epoch 低 8 位为 db 实例号（1..100），高 56 位为 Unix 毫秒时间戳。
/// 高 56 位可表示到约公元 228 万年，现实时间戳左移 8 位不会溢出 uint64；
/// Redis Lua/cjson 以 double 比较 epoch，当前 epoch ≈ 4.5e14 < 2^53，约公元 3085 年前保持精确。
inline constexpr uint64_t kEpochInstanceBits = 8;
inline constexpr uint64_t kEpochInstanceMask = (1ULL << kEpochInstanceBits) - 1;

/// 会话校验通过后的权威路由 epoch 判定（与 SessionVerifyResp.code 的失败语义一致）：
///   route_code 为 RouteStore::AsyncGet 的回调码（0=成功，-3=未找到，其余为读取失败）。
///   返回 0 并写出 epoch：路由存在、归属该玩家且 epoch>0；
///   返回 1：路由缺失或无效（epoch==0 / 归属不一致）；
///   返回 2：路由读取失败。
int ResolveSessionEpoch(int route_code, const PlayerRoute& route, uint64_t player_id,
                        uint64_t& epoch);

/// Redis 读写（回调式；失败通过 code 返回，不抛异常、不打日志到业务层）。
class RouteStore
{
public:
    using GetCb = std::function<void(int code, const PlayerRoute&)>;
    using SetCb = std::function<void(int code)>;

    RouteStore(RedisConnectionPool* pool, RouteOptions opts)
        : pool_(pool), opts_(std::move(opts)) {}

    std::string Key(uint64_t player_id) const;

    void AsyncGet(uint64_t player_id, GetCb cb);
    void AsyncSet(const PlayerRoute& route, SetCb cb);
    /// epoch==0 无条件删；epoch!=0 用 Lua 原子比较 JSON 里的 epoch 一致才删（CAS）。
    void AsyncDel(uint64_t player_id, uint64_t epoch, SetCb cb);

    const RouteOptions& Options() const { return opts_; }

private:
    RedisConnectionPool* pool_{nullptr};
    RouteOptions         opts_;
};

} // namespace gb::db
} // export
