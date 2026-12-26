#pragma once
// ============================================================================
// server/db_server/route_store.h — 玩家路由花名册（Redis 权威 + 内存视图）
//
// Redis：player_route:<player_id> → PlayerRoute JSON（SETEX，TTL 与 session 对齐）
// 纯逻辑：RouteTable 维护内存视图与 epoch 递增；可独立单测，不碰网络。
// ============================================================================
#include "middleware/redis/redis_connection.h"
#include "middleware/redis/redis_pool.h"

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>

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
    std::string key_prefix{"player_route:"};
    int         ttl_sec{86400};
};

/// 内存视图：只做增删查与 epoch 递增，供选址与单测使用。
/// 每片独占一份 RouteTable；加内部互斥是因为 Redis 异步回调可能落在 IO 线程，
/// 与分片 Worker 线程对同一片表的读写并发。
class RouteTable
{
public:
    bool        Set(const PlayerRoute& route, std::string& err);
    bool        Del(uint64_t player_id);
    /// 返回内部指针（有效期至下一次增删改）；单测/诊断使用。
    const PlayerRoute* Get(uint64_t player_id) const;
    uint64_t    NextEpoch(uint64_t player_id) const;
    std::size_t Size() const;
    void        Clear();

private:
    mutable std::mutex              mutex_;
    std::map<uint64_t, PlayerRoute> routes_;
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
    void AsyncDel(uint64_t player_id, SetCb cb);

    const RouteOptions& Options() const { return opts_; }

private:
    RedisConnectionPool* pool_{nullptr};
    RouteOptions         opts_;
};

} // namespace gb::db
