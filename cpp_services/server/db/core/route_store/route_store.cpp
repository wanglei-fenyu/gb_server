module;
#include <atomic>
#include <algorithm>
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

RouteTable::RouteTable(int db_instance_id)
    : instance_id_(static_cast<uint8_t>(db_instance_id & static_cast<int>(kEpochInstanceMask)))
{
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

std::optional<PlayerRoute> RouteTable::Get(uint64_t player_id) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = routes_.find(player_id);
    return it == routes_.end() ? std::nullopt : std::optional<PlayerRoute>(it->second);
}

uint64_t RouteTable::NextEpoch(uint64_t player_id, uint64_t min_epoch) const
{
    // 纪元/时钟回拨安全：候选值必须大于现存路由 epoch、调用方给的 min_epoch
    // （OnRoutePick 从 Redis 读到的权威路由代次）和进程内全局最后签发值。
    // 高 56 位为毫秒基数，低 8 位固定写本 db 实例号；需要进位时只抬高毫秒基数，
    // 因此不同 db 进程不会签发相同 epoch，而同一进程内严格递增。
    // 时间假设：高 56 位可表示到约公元 228 万年，现实时间戳左移 8 位不会溢出 uint64。
    const uint64_t now_ms = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
    const uint64_t instance_bits = static_cast<uint64_t>(instance_id_);
    static std::atomic<uint64_t> last_issued{0};

    std::lock_guard<std::mutex> lock(mutex_);

    uint64_t floor = last_issued.load(std::memory_order_relaxed);
    if (const auto it = routes_.find(player_id); it != routes_.end())
        floor = std::max(floor, it->second.epoch);
    floor = std::max(floor, min_epoch);

    uint64_t ms        = std::max(now_ms, floor >> kEpochInstanceBits);
    uint64_t candidate = (ms << kEpochInstanceBits) | instance_bits;
    if (candidate <= floor)
        candidate = (((floor >> kEpochInstanceBits) + 1) << kEpochInstanceBits) | instance_bits;

    // 抬高全局计数后才返回：路由随后被删除，下一次签发也不会重用这个值。
    uint64_t prev = last_issued.load(std::memory_order_relaxed);
    for (;;)
    {
        if (candidate <= prev)
            candidate = (((prev >> kEpochInstanceBits) + 1) << kEpochInstanceBits) | instance_bits;
        if (last_issued.compare_exchange_weak(prev, candidate, std::memory_order_relaxed))
            break;
    }
    return candidate;
}

int ResolveSessionEpoch(int route_code, const PlayerRoute& route, uint64_t player_id,
                        uint64_t& epoch)
{
    epoch = 0;
    if (route_code != 0)
        return route_code == -3 ? 1 : 2;
    if (route.player_id != player_id || route.epoch == 0)
        return 1;
    epoch = route.epoch;
    return 0;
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
