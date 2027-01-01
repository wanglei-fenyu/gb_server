module;
#include <atomic>
#include <chrono>
#include <glaze/glaze.hpp>

#include <string>
#include <mutex>
#include <utility>
#include <cstdint>
#include <cstddef>
#include <asio.hpp>
#include <asio/error.hpp>
#include <memory>
#include <functional>
#include <map>
#include <vector>
#include <set>
module gb.server.db.core;
import gb.base.metrics;
import gb.base.misc;
import gb.middleware.etcd;
import gb.middleware.postgres;
import gb.middleware.redis;
import gb.net.base;
namespace gb::db
{

namespace
{
/// 条件删除：仅当 Redis 里路由 JSON 的 epoch 与请求一致才删（顶号/重登后旧下线不误删新路由）。
/// 值损坏 / 非 JSON 时直接删掉，避免坏键残留；键不存在返回 0（幂等）。
constexpr const char* kDelIfEpochScript = R"LUA(
local v = redis.call('GET', KEYS[1])
if not v then return 0 end
local ok, obj = pcall(cjson.decode, v)
if not ok or type(obj) ~= 'table' then
  return redis.call('DEL', KEYS[1])
end
if tonumber(obj['epoch']) == tonumber(ARGV[1]) then
  return redis.call('DEL', KEYS[1])
end
return 0
)LUA";
} // namespace

bool EncodeRoute(const PlayerRoute& route, std::string& out)
{
    out.clear();
    return !glz::write_json(route, out);
}

bool DecodeRoute(const std::string& json, PlayerRoute& out)
{
    auto parsed = glz::read_json<PlayerRoute>(json);
    if (!parsed)
        return false;
    out = std::move(*parsed);
    return out.player_id != 0;
}

bool RouteTable::Set(const PlayerRoute& route, std::string& err)
{
    if (route.player_id == 0 || route.group < 0 || route.game_instance <= 0)
    {
        err = "route_store: 路由字段非法";
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = routes_.find(route.player_id);
    if (it != routes_.end() && route.epoch < it->second.epoch)
    {
        err = "route_store: 拒绝旧 epoch " + std::to_string(route.epoch) +
              "（当前 " + std::to_string(it->second.epoch) + "）";
        return false;
    }
    routes_[route.player_id] = route;
    return true;
}

bool RouteTable::Del(uint64_t player_id, uint64_t epoch)
{
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = routes_.find(player_id);
    if (it == routes_.end())
        return false;
    if (epoch != 0 && it->second.epoch != epoch)
        return false;
    routes_.erase(it);
    return true;
}

const PlayerRoute* RouteTable::Get(uint64_t player_id) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = routes_.find(player_id);
    return it == routes_.end() ? nullptr : &it->second;
}

uint64_t RouteTable::NextEpoch(uint64_t player_id) const
{
    // 纪元/时钟回拨安全：全局 max(当前毫秒, 上次签发+1) + 每玩家已签发下限，
    // 保证任意两次签发严格递增；路由被删或进程重启后也不会回到 1。
    const uint64_t now_ms = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
    static std::atomic<uint64_t> last_issued{0};

    std::lock_guard<std::mutex> lock(mutex_);

    uint64_t candidate = now_ms;
    uint64_t prev      = last_issued.load(std::memory_order_relaxed);
    for (;;)
    {
        if (candidate <= prev)
            candidate = prev + 1;
        if (last_issued.compare_exchange_weak(prev, candidate, std::memory_order_relaxed))
            break;
    }

    if (const auto it = routes_.find(player_id); it != routes_.end() && candidate <= it->second.epoch)
        candidate = it->second.epoch + 1;
    uint64_t& floor_epoch = last_epochs_[player_id];
    if (candidate <= floor_epoch)
        candidate = floor_epoch + 1;
    floor_epoch = candidate;

    uint64_t cur = last_issued.load(std::memory_order_relaxed);
    while (candidate > cur &&
           !last_issued.compare_exchange_weak(cur, candidate, std::memory_order_relaxed))
    {
    }
    return candidate;
}

std::size_t RouteTable::Size() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return routes_.size();
}

void RouteTable::Clear()
{
    std::lock_guard<std::mutex> lock(mutex_);
    routes_.clear();
}

std::string RouteStore::Key(uint64_t player_id) const
{
    return opts_.key_prefix + std::to_string(player_id);
}

void RouteStore::AsyncGet(uint64_t player_id, GetCb cb)
{
    auto* conn = pool_ ? pool_->GetConnection() : nullptr;
    if (!conn)
    {
        if (cb) cb(-1, PlayerRoute{});
        return;
    }
    conn->AsyncGet(Key(player_id), [cb](RedisError err, std::string value) {
        if (err || value.empty())
        {
            if (cb) cb(err ? -2 : -3, PlayerRoute{}); // -2 Redis 错误, -3 未找到
            return;
        }
        PlayerRoute route;
        if (!DecodeRoute(value, route))
        {
            if (cb) cb(-4, PlayerRoute{}); // 值损坏
            return;
        }
        if (cb) cb(0, route);
    });
}

void RouteStore::AsyncSet(const PlayerRoute& route, SetCb cb)
{
    auto* conn = pool_ ? pool_->GetConnection() : nullptr;
    if (!conn)
    {
        if (cb) cb(-1);
        return;
    }
    std::string value;
    if (!EncodeRoute(route, value))
    {
        if (cb) cb(-4);
        return;
    }
    conn->AsyncSetEx(Key(route.player_id), value, opts_.ttl_sec,
                     [cb](RedisError err) { if (cb) cb(err ? -2 : 0); });
}

void RouteStore::AsyncDel(uint64_t player_id, uint64_t epoch, SetCb cb)
{
    auto* conn = pool_ ? pool_->GetConnection() : nullptr;
    if (!conn)
    {
        if (cb) cb(-1);
        return;
    }
    if (epoch == 0)
    {
        conn->AsyncDel(Key(player_id), [cb](RedisError /*err*/, int64_t /*removed*/) {
            if (cb) cb(0); // 删除幂等：键不存在也视为成功
        });
        return;
    }
    conn->AsyncEval(kDelIfEpochScript, {Key(player_id)}, {std::to_string(epoch)},
                    [cb](RedisError err, RedisValue v) {
                        if (err || v.is_error())
                        {
                            if (cb) cb(-2);
                            return;
                        }
                        // 0 = 键不存在或 epoch 不一致（已被新登录覆盖），都算幂等成功
                        if (cb) cb(0);
                    });
}

} // namespace gb::db
