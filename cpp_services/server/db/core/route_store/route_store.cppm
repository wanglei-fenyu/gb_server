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
class RouteTable
{
public:
    bool        Set(const PlayerRoute& route, std::string& err);
    /// 删除：epoch==0 无条件删（兼容旧调用）；epoch!=0 仅当现存路由 epoch 一致才删，
    /// 旧会话延迟到达的下线通知不会误删玩家重新登录后写入的新路由。
    bool        Del(uint64_t player_id, uint64_t epoch = 0);
    /// 返回内部指针（有效期至下一次增删改）；单测/诊断使用。
    const PlayerRoute* Get(uint64_t player_id) const;
    /// 签发新 epoch：毫秒时间戳起步、进程内严格递增（删除路由 / 进程重启都不回落），
    /// 避免重新登录拿到与旧会话相同的 epoch 使下线条件删除失效。
    uint64_t    NextEpoch(uint64_t player_id) const;
    std::size_t Size() const;
    void        Clear();

private:
    mutable std::mutex              mutex_;
    std::map<uint64_t, PlayerRoute> routes_;
    /// 每玩家已签发过的最大 epoch（进程生命周期内保留），
    /// 保证同一玩家并发/交错登录时返回值严格递增，不依赖路由是否已写入。
    mutable std::map<uint64_t, uint64_t> last_epochs_;
};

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
