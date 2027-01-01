// ============================================================================
// gb.server.gateway.app : link — GameLinkManager 到 game 的连接管理
// ============================================================================
module;
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>
class Ping;
class Pong;
class ClientMessage;
class EchoMessage;
class MailSend;
class ChatMessage;
class EnterSceneReq;
class EnterSceneResp;
class PlayerDataGetReq;
class PlayerDataGetResp;
class PlayerDataSetReq;
class PlayerDataSetResp;

export module gb.server.gateway.app : link;
import gb.base.metrics;
import gb.contracts;
import gb.middleware.etcd;
import gb.net.io;
import gb.runtime.app;
import gb.runtime.worker;
import gb.server.gateway.core;
import gb.base.proto_fwd;
export {
// ============================================================================
// server/gateway/app/link/link.cppm — gate → 同组 game 的 TCP 专线管理
//
// 链路表不读静态端口表：由 GameDiscovery 从 etcd 发现同组 game 实例并 watch
// 变化（/<cluster>/groups/<group>/game/<instance> → ServiceInstance JSON 的 tcp_addr），
// 调 Sync() 动态增删 / 地址变化重连；一条 gate 只连同组的 game 实例（跨组拒绝）。
// 复用现有 gb::Client + NetworkManager 派发：game 的回包走和客户端消息
// 同一套 Listen/Dispatch，避免另起一套协议栈。
// ============================================================================


namespace gb::gateway
{

class GameLinkManager
{
public:
    explicit GameLinkManager(int group) : group_(group) {}

    /// 创建 gb::Client 并挂到 NetworkManager（此时还没有 game 链路，等发现结果 Sync）。
    void Start();
    void Stop();

    bool Has(int game_instance) const;
    bool Send(int game_instance, const gb::Meta& meta,
              const google::protobuf::Message& msg);
    /// 按收到回包的专线会话反查所属 game 实例；不在链路表中返回 0。
    /// 用于校验回包确实来自该玩家绑定的 game，防止串线错投。
    int  InstanceOfSession(const gb::SessionPtr& session) const;

    /// 用 etcd 发现结果同步链路表：新增 Connect、地址变化重连、消失断开。
    /// 只由发现回调所在线程调用（当前是 shard 0 Worker）；内部加锁，
    /// 其他分片线程的 Send / Has 可并发调用。
    void Sync(const std::vector<gb::ServiceInstance>& games);

    std::size_t LinkCount() const;
    int         Group() const { return group_; }
    /// 连接键：把 group / instance 编进 uint64，避免不同组实例号撞车。
    static uint64_t KeyOf(int group, int instance);

private:
    using LinkList = std::vector<GameLink>;
    using LinkSnapshot = std::shared_ptr<const LinkList>;

    /// 读路径无锁：load 快照后在本次调用内保活，写端（Sync/Start/Stop）串行替换快照。
    LinkSnapshot LoadLinks() const;
    std::shared_ptr<gb::Client> LoadClient() const;

    int                         group_{0};
    /// 仅保护 Start / Stop / Sync 的写操作（连接增删改流程），读路径不取此锁。
    mutable std::mutex          mutex_;
    std::atomic<LinkSnapshot>   links_{std::make_shared<const LinkList>()};
    std::atomic<std::shared_ptr<gb::Client>> client_{nullptr};
};

} // namespace gb::gateway
} // export
