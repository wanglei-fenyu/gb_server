// ============================================================================
// gb.server.db.core : group_ring — DynamicGroupRing 组权重环
// ============================================================================
module;
#include <string>
#include <memory>
#include <map>
#include <mutex>
#include <vector>

export module gb.server.db.core : group_ring;
import :player_picker;
import gb.base.metrics;
import gb.base.misc;
import gb.middleware.etcd;
import gb.middleware.postgres;
import gb.middleware.redis;
import gb.net.base;
export {
// ============================================================================
// server/db/core/group_ring/db_core-group_ring.cppm — 从 etcd 在线 game 动态维护选组权重环
//
// 玩家首次登录选组不再读 config.yml 的 groups 段：
//   - 每台 game 启动时用 -w 声明性能权重（默认 1），注册进 etcd JSON 的 weight；
//   - 组权重 = 该组当前在线 game 的 weight 之和（某组全部下线即自动从环中消失）；
//   - 在线 game 快照变化（上下线 / 改权重重启）时重建 PlayerPicker 的 hash 环，
//     新玩家按实时权重分布，已有玩家由 Redis 花名册固定不迁移。
//
// 调用方（route.pick Worker、HTTP 登录线程）每次选址前调用 Sync() 即可；
// 内部加锁并在权重表未变时直接返回，不会每次请求都重建环。
// ============================================================================


namespace gb::db
{

/// 从在线 game 实例快照聚合每组权重：组内 weight 之和（缺失/0 按 1）。
std::map<int, int> GroupWeightsFromGames(const std::vector<gb::ServiceInstance>& games);

class DynamicGroupRing
{
public:
    DynamicGroupRing(std::shared_ptr<gb::PlayerPicker>      picker,
                     std::shared_ptr<gb::ServiceDirectory> games,
                     int                                     virtual_nodes);

    /// 若目录中在线 game 的组权重表变化则重建选组环；成功返回 true。
    bool Sync(std::string* err = nullptr);

    std::shared_ptr<gb::PlayerPicker> Picker() const { return picker_; }
    /// 当前环使用的组权重（copy）；无在线 game 时为空。
    std::map<int, int> Weights() const;

private:
    std::shared_ptr<gb::PlayerPicker>      picker_;
    std::shared_ptr<gb::ServiceDirectory>  games_;
    int                                    virtual_nodes_{64};
    mutable std::mutex                     mutex_;
    std::map<int, int>                     weights_;
    bool                                   initialized_{false};
};

} // namespace gb::db
} // export
