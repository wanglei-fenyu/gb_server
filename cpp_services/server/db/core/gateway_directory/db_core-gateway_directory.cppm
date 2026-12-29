// ============================================================================
// gb.server.db.core : gateway_directory — IGatewayDirectory 与 EtcdGatewayDirectory
// ============================================================================
module;
#include <cstdint>
#include <string>
#include <memory>

export module gb.server.db.core : gateway_directory;
import gb.base.metrics;
import gb.base.misc;
import gb.middleware.etcd;
import gb.middleware.postgres;
import gb.middleware.redis;
import gb.net.base;
export {
// ============================================================================
// server/db/core/gateway_directory/db_core-gateway_directory.cppm — db 侧在线 gateway 目录（etcd 快照视图）
//
// db HTTP /api/login 与 /api/session/verify 需要返回一个当前可连接的 gateway
// 地址。地址不再在进程启动时从 config.yml 算死，而是每次请求实时读 etcd
// 服务发现快照（/<cluster>/services/<name>/<instance>，由 ServiceDirectory 维护）：
//   - 组归属由 DynamicGroupRing 从在线 game 的 -w 权重实时聚合决定（与 route.pick 一致）；
//   - 只返回同组且当前在线的 gateway，gateway 扩缩容 / 上下线立即生效；
//   - Redis 里缓存的旧地址若已不在线，会被重新挑选覆盖。
// ============================================================================

namespace gb
{
class PlayerPicker;
} // namespace gb

namespace gb::db
{

class DynamicGroupRing;

/// 抽象：实时查询在线 gateway（实现可替换，便于单测与后续换数据源）。
class IGatewayDirectory
{
public:
    virtual ~IGatewayDirectory() = default;

    /// 为玩家挑一个同组在线 gateway（ip:port）；同组无可用实例返回空串。
    virtual std::string PickForPlayer(uint64_t player_id) const = 0;

    /// 某地址当前是否仍在线（用于判断 Redis 中缓存的旧地址是否过期）。
    virtual bool IsOnline(const std::string& addr) const = 0;
};

/// etcd 实现：读 ServiceDirectory 的 gateway 快照，按 DynamicGroupRing 实时选组。
class EtcdGatewayDirectory : public IGatewayDirectory
{
public:
    EtcdGatewayDirectory(std::shared_ptr<gb::ServiceDirectory> directory,
                         std::shared_ptr<DynamicGroupRing>    ring);

    std::string PickForPlayer(uint64_t player_id) const override;
    bool        IsOnline(const std::string& addr) const override;

private:
    std::shared_ptr<gb::ServiceDirectory> directory_;
    std::shared_ptr<DynamicGroupRing>     ring_;
};

} // namespace gb::db
} // export
