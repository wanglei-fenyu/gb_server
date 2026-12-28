#pragma once
// ============================================================================
// server/db_server/scene_store.h — 片归属表 + 玩家场景位置（Redis，db 代理）
//
// 两个键，读写都只走本模块（game / scene 通过 gb.db.req 请求，不直连 Redis）：
//   - hash  gb:slices               field=slice_id → SliceRoute JSON（权威归属）
//           首次进入时一处 Lua 内 HGET + HSET 完成「已有返回 / 没有登记」，
//           直接返回权威值；不发 pub/sub、不维护本地快照。
//   - key   player_scene:<player_id> → PlayerScene JSON（覆盖写，进/切场景成功后写）
//           删除按 scene_instance + slice_id 条件删（旧场景延迟 leave 不会误删新位置）；
//           长 TTL 仅作删除丢失时的兜底。
// ============================================================================
#include "middleware/redis/redis_connection.h"
#include "middleware/redis/redis_pool.h"
#include "middleware/redis/slice_directory.h"

#include <cstdint>
#include <functional>
#include <string>

// glaze 反射要求全局命名空间 + 外部链接
struct GbPlayerScene
{
    uint64_t    player_id{0};
    uint64_t    slice_id{0};
    int         scene_instance{0};
    std::string kcp_addr;
};

namespace gb::db
{

using PlayerScene = ::GbPlayerScene;

bool EncodePlayerScene(const PlayerScene& scene, std::string& out);
bool DecodePlayerScene(const std::string& json, PlayerScene& out);

struct SceneStoreOptions
{
    std::string slice_hash_key{gb::SliceDirectory::kHashKey};
    std::string presence_prefix{"player_scene:"};
    /// 兜底 TTL（秒）：默认 7 天；玩家离开场景/离线会立即条件删除。
    int         ttl_sec{604800};
};

class SceneStore
{
public:
    using ResolveCb = std::function<void(int code, const SliceRoute&)>;
    using GetCb     = std::function<void(int code, const PlayerScene&)>;
    using SetCb     = std::function<void(int code)>;

    SceneStore(RedisConnectionPool* pool, SceneStoreOptions opts)
        : pool_(pool), opts_(std::move(opts)) {}

    std::string SceneKey(uint64_t player_id) const;

    /// 片归属解析：已登记返回现有记录；未登记则用 candidate 首次登记。
    /// 一条 Lua 原子完成 HGET + HSET，返回 Redis 里的权威 JSON。
    void AsyncResolveSlice(uint64_t slice_id, const SceneCandidate& candidate,
                           uint64_t epoch, ResolveCb cb);

    void AsyncGetScene(uint64_t player_id, GetCb cb);
    /// 覆盖写玩家当前位置（上线/进场景/切图成功后调用，SETEX 刷新兜底 TTL）。
    void AsyncBindScene(const PlayerScene& scene, SetCb cb);
    /// 条件删除：仅当现存记录的 scene_instance + slice_id 与调用方一致才删；
    /// 键不存在或已被新场景覆盖都视为幂等成功。
    void AsyncUnbindScene(uint64_t player_id, int scene_instance, uint64_t slice_id,
                          SetCb cb);

    const SceneStoreOptions& Options() const { return opts_; }

private:
    RedisConnectionPool* pool_{nullptr};
    SceneStoreOptions    opts_;
};

} // namespace gb::db
