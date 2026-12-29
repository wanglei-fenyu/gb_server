module;
#include <glaze/glaze.hpp>

#include <string>
#include <utility>
#include <cstdint>
#include <asio.hpp>
#include <asio/error.hpp>
#include <memory>
#include <functional>
#include <map>
#include <mutex>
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

/// 首次登记 CAS（无 pub/sub）：HGET 命中直接返回权威值；未命中写入候选并返回。
/// EVAL 在 Redis 单线程内原子执行，两个 game 并发首次解析时也只有第一个写入生效。
constexpr const char* kResolveSliceScript = R"LUA(
local cur = redis.call('HGET', KEYS[1], ARGV[1])
if cur then return cur end
redis.call('HSET', KEYS[1], ARGV[1], ARGV[2])
return ARGV[2]
)LUA";

/// 条件删除玩家场景位置：仅当现存记录的 scene_instance + slice_id 与调用方一致才删；
/// 值损坏时直接删键避免残留；键不存在返回 0（幂等）。
constexpr const char* kUnbindIfMatchScript = R"LUA(
local v = redis.call('GET', KEYS[1])
if not v then return 0 end
local ok, obj = pcall(cjson.decode, v)
if not ok or type(obj) ~= 'table' then
  return redis.call('DEL', KEYS[1])
end
if tonumber(obj['scene_instance']) == tonumber(ARGV[1]) and
   tonumber(obj['slice_id']) == tonumber(ARGV[2]) then
  return redis.call('DEL', KEYS[1])
end
return 0
)LUA";

std::string ValueString(const RedisValue& v)
{
    return v.is_str() ? v.str_val : std::string();
}

} // namespace

bool EncodePlayerScene(const PlayerScene& scene, std::string& out)
{
    out.clear();
    return !glz::write_json(scene, out);
}

bool DecodePlayerScene(const std::string& json, PlayerScene& out)
{
    auto parsed = glz::read_json<PlayerScene>(json);
    if (!parsed)
        return false;
    out = std::move(*parsed);
    return out.player_id != 0 && out.slice_id != 0 && out.scene_instance > 0 &&
           !out.kcp_addr.empty();
}

std::string SceneStore::SceneKey(uint64_t player_id) const
{
    return opts_.presence_prefix + std::to_string(player_id);
}

void SceneStore::AsyncResolveSlice(uint64_t slice_id, const SceneCandidate& candidate,
                                   uint64_t epoch, ResolveCb cb)
{
    if (!pool_)
    {
        if (cb) cb(-1, SliceRoute{});
        return;
    }
    SliceRoute proposed;
    proposed.slice_id       = slice_id;
    proposed.scene_instance = candidate.instance;
    proposed.kcp_addr       = candidate.kcp_addr;
    proposed.epoch          = epoch;
    std::string json;
    if (!SliceDirectory::Encode(proposed, json))
    {
        if (cb) cb(-4, SliceRoute{});
        return;
    }
    auto* conn = pool_->GetConnection();
    if (!conn)
    {
        if (cb) cb(-1, SliceRoute{});
        return;
    }
    const std::string field = SliceDirectory::Field(slice_id);
    conn->AsyncEval(kResolveSliceScript, {opts_.slice_hash_key}, {field, json},
                    [cb](RedisError err, RedisValue v) {
                        if (err || v.is_error())
                        {
                            if (cb) cb(-2, SliceRoute{});
                            return;
                        }
                        SliceRoute route;
                        if (!SliceDirectory::Decode(ValueString(v), route) ||
                            route.slice_id == 0)
                        {
                            if (cb) cb(-4, SliceRoute{});
                            return;
                        }
                        if (cb) cb(0, route);
                    });
}

void SceneStore::AsyncGetScene(uint64_t player_id, GetCb cb)
{
    auto* conn = pool_ ? pool_->GetConnection() : nullptr;
    if (!conn)
    {
        if (cb) cb(-1, PlayerScene{});
        return;
    }
    conn->AsyncGet(SceneKey(player_id), [cb](RedisError err, std::string value) {
        if (err || value.empty())
        {
            if (cb) cb(err ? -2 : -3, PlayerScene{}); // -2 Redis 错误, -3 未找到
            return;
        }
        PlayerScene scene;
        if (!DecodePlayerScene(value, scene))
        {
            if (cb) cb(-4, PlayerScene{}); // 值损坏
            return;
        }
        if (cb) cb(0, scene);
    });
}

void SceneStore::AsyncBindScene(const PlayerScene& scene, SetCb cb)
{
    auto* conn = pool_ ? pool_->GetConnection() : nullptr;
    if (!conn)
    {
        if (cb) cb(-1);
        return;
    }
    std::string value;
    if (!EncodePlayerScene(scene, value))
    {
        if (cb) cb(-4);
        return;
    }
    conn->AsyncSetEx(SceneKey(scene.player_id), value, opts_.ttl_sec,
                     [cb](RedisError err) { if (cb) cb(err ? -2 : 0); });
}

void SceneStore::AsyncUnbindScene(uint64_t player_id, int scene_instance,
                                  uint64_t slice_id, SetCb cb)
{
    auto* conn = pool_ ? pool_->GetConnection() : nullptr;
    if (!conn)
    {
        if (cb) cb(-1);
        return;
    }
    conn->AsyncEval(kUnbindIfMatchScript, {SceneKey(player_id)},
                    {std::to_string(scene_instance), std::to_string(slice_id)},
                    [cb](RedisError err, RedisValue v) {
                        if (err || v.is_error())
                        {
                            if (cb) cb(-2);
                            return;
                        }
                        // 0 = 键不存在或已被新场景覆盖，都算幂等成功
                        if (cb) cb(0);
                    });
}

} // namespace gb::db
