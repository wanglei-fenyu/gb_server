#pragma once
// ============================================================================
// server/gateway_server/game_link_manager.h — gate → 同组 game 的 TCP 专线管理
//
// 一条 gate 只连同组的 game 实例（跨组拒绝），链路表由 group 配置 +
// 端口表静态构造，运行期可由 etcd 发现结果替换。
// 复用现有 gb::Client + NetworkManager 派发：game 的回包走和客户端消息
// 同一套 Listen/Dispatch，避免另起一套协议栈。
// ============================================================================
#include "network/io/client.h"
#include "network/io/message_meta.h"

#include <cstdint>
#include <google/protobuf/message.h>
#include <memory>
#include <string>
#include <vector>

namespace gb::gateway
{

struct GameLink
{
    int         instance{0};
    std::string addr;
    uint64_t    key{0};
};

class GameLinkManager
{
public:
    /// links 只应包含同组 game 实例。
    explicit GameLinkManager(int group, std::vector<GameLink> links)
        : group_(group), links_(std::move(links)) {}

    /// 建立出向连接并让回包进入 NetworkManager::Dispatch。
    bool Start(std::string& err);
    void Stop();

    bool Has(int game_instance) const;
    bool Send(int game_instance, const gb::Meta& meta,
              const google::protobuf::Message& msg);

    const std::vector<GameLink>& Links() const { return links_; }
    int  Group() const { return group_; }
    /// 连接键：把 group / instance 编进 uint64，避免不同组实例号撞车。
    static uint64_t KeyOf(int group, int instance);

private:
    int                      group_{0};
    std::vector<GameLink>    links_;
    std::unique_ptr<gb::Client> client_;
};

} // namespace gb::gateway
