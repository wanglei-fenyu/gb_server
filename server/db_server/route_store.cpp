#include "route_store.h"

#include <glaze/glaze.hpp>

namespace gb::db
{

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

bool RouteTable::Del(uint64_t player_id)
{
    std::lock_guard<std::mutex> lock(mutex_);
    return routes_.erase(player_id) > 0;
}

const PlayerRoute* RouteTable::Get(uint64_t player_id) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = routes_.find(player_id);
    return it == routes_.end() ? nullptr : &it->second;
}

uint64_t RouteTable::NextEpoch(uint64_t player_id) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = routes_.find(player_id);
    return it == routes_.end() ? 1 : it->second.epoch + 1;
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

void RouteStore::AsyncDel(uint64_t player_id, SetCb cb)
{
    auto* conn = pool_ ? pool_->GetConnection() : nullptr;
    if (!conn)
    {
        if (cb) cb(-1);
        return;
    }
    conn->AsyncDel(Key(player_id), [cb](RedisError /*err*/, int64_t /*removed*/) {
        if (cb) cb(0); // 删除幂等：键不存在也视为成功
    });
}

} // namespace gb::db
