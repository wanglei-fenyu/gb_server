module;
#include <source_location>
#include <utility>
#include <vector>

#include <string>
#include <memory>
#include <cstdint>
#include <cstddef>
#include <asio.hpp>
#include <asio/error.hpp>
#include <functional>
#include <map>
#include <mutex>
#include <set>
module gb.server.db.core;
import gb.base.log;
import gb.base.metrics;
import gb.base.misc;
import gb.middleware.etcd;
import gb.middleware.postgres;
import gb.middleware.redis;
import gb.net.base;
namespace gb::db
{

EtcdGatewayDirectory::EtcdGatewayDirectory(std::shared_ptr<gb::ServiceDirectory> directory,
                                           std::shared_ptr<DynamicGroupRing>    ring)
    : directory_(std::move(directory)), ring_(std::move(ring))
{
}

std::string EtcdGatewayDirectory::PickForPlayer(uint64_t player_id) const
{
    if (!directory_ || !ring_)
        return {};

    // 组归属与 route.pick 一致：先按 etcd 在线 game 刷新组权重环，
    // 再用玩家 ID 一致性 hash 定组，最后在组内在线 gate 里选。
    std::string err;
    if (!ring_->Sync(&err))
        gb::log::Warn(std::source_location::current(), "EtcdGatewayDirectory: sync group ring failed: {}", err);

    auto picker = ring_->Picker();
    const int group = picker ? picker->PickGroup(player_id) : -1;
    if (group < 0)
        return {};

    std::vector<std::string> addrs;
    for (const auto& inst : directory_->Instances("gateway", group))
    {
        if (!inst.tcp_addr.empty())
            addrs.push_back(inst.tcp_addr);
    }
    if (addrs.empty())
        return {};

    // 同一玩家在同一批在线 gate 里固定选同一个（确定性、分散流量）。
    const uint64_t h = gb::PlayerPicker::Hash("gateway:" + std::to_string(player_id));
    return addrs[static_cast<std::size_t>(h % addrs.size())];
}

bool EtcdGatewayDirectory::IsOnline(const std::string& addr) const
{
    if (!directory_ || addr.empty())
        return false;
    for (const auto& inst : directory_->Instances("gateway"))
    {
        if (inst.tcp_addr == addr)
            return true;
    }
    return false;
}

} // namespace gb::db
