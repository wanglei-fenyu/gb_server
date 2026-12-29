// ============================================================================
// gb.server.gateway.core : game_link — GameLink/GameLinkChanges 与 DiffGameLinks
// ============================================================================
module;
#include <cstdint>
#include <map>
#include <string>
#include <vector>

export module gb.server.gateway.core : game_link;
import gb.contracts;
import gb.net.io;
export {
// ============================================================================
// server/gateway/core/game_link/gateway_core-game_link.cppm — 链路表差异计算（纯逻辑，可单测）
//
// 输入当前链路表与 etcd 发现到的期望列表（instance + tcp_addr），输出：
//   added     新增的 game（需要 Connect）
//   changed   同实例但地址变化（需要先断旧连接再 Connect 新地址）
//   removed   已下线的 game（需要断开旧连接）
// 不碰网络 / 配置 / etcd，方便直接单测发现事件带来的增删改。
// ============================================================================

namespace gb::gateway
{

struct GameLink
{
    int         instance{0};
    std::string addr;
    uint64_t    key{0};
};

struct GameLinkChanges
{
    std::vector<GameLink> added;
    std::vector<GameLink> changed;
    std::vector<GameLink> removed;
};

/// 期望表里 instance <= 0 或 addr 为空的项直接忽略；同实例重复出现时后者覆盖前者。
inline GameLinkChanges DiffGameLinks(const std::vector<GameLink>& current,
                                     const std::vector<GameLink>& desired)
{
    std::map<int, const GameLink*> desired_by_instance;
    for (const auto& link : desired)
    {
        if (link.instance <= 0 || link.addr.empty())
            continue;
        desired_by_instance[link.instance] = &link;
    }

    std::map<int, const GameLink*> current_by_instance;
    for (const auto& link : current)
    {
        if (link.instance > 0)
            current_by_instance[link.instance] = &link;
    }

    GameLinkChanges changes;
    for (const auto& [instance, want] : desired_by_instance)
    {
        const auto it = current_by_instance.find(instance);
        if (it == current_by_instance.end())
            changes.added.push_back(*want);
        else if (it->second->addr != want->addr)
            changes.changed.push_back(*want);
    }
    for (const auto& link : current)
    {
        if (link.instance > 0 &&
            desired_by_instance.find(link.instance) == desired_by_instance.end())
            changes.removed.push_back(link);
    }
    return changes;
}

} // namespace gb::gateway
} // export
