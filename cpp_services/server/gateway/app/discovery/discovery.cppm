// ============================================================================
// gb.server.gateway.app : discovery — GameDiscovery 在线 game 服务发现、DbDiscovery 在线 db 服务发现
// ============================================================================
module;
#include <memory>
#include <string>
#include <utility>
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

export module gb.server.gateway.app : discovery;
import gb.base.metrics;
import gb.contracts;
import gb.middleware.etcd;
import gb.net.io;
import gb.runtime.app;
import gb.runtime.worker;
import gb.server.gateway.core;
import gb.base.proto_fwd;
import :link;
export {
// ============================================================================
// server/gateway/app/discovery/discovery.cppm — 按组发现 game 并同步链路表
//
// 数据来源：game 启动时注册到 etcd 的组键
//   /<cluster>/groups/<group>/game/<instance> → ServiceInstance JSON（tcp_addr 为业务端口）
// 实际 watch/ls/解码复用通用 ServiceDirectory（gb.middleware.etcd），本类只负责
// 把按组过滤后的实例列表同步给 GameLinkManager。
// DbDiscovery 监听 /<cluster>/services/db/<instance>（db 不分组），只提供在线实例号快照，
// 供各分片 Worker 在玩家离线时选 route.del 的 owner 实例。
// 线程模型：Start/Stop/Sync 由 gateway shard 0 Worker 调用；ServiceDirectory 的读快照可跨线程
// （DbDiscovery::InstanceIds 内部读取原子快照，可在任意分片 Worker 线程调用）。
// ============================================================================


namespace gb::gateway
{

class GameDiscovery
{
public:
    GameDiscovery(int group, std::shared_ptr<GameLinkManager> links)
        : group_(group), links_(std::move(links))
    {
    }
    ~GameDiscovery();

    /// 建立 watch 并拉取一次全量列表；失败返回 false 并填 err。
    bool Start(std::string& err);
    /// 取消 watch（清理阶段在主线程调用安全）；幂等。
    void Stop();

    int         Group() const { return group_; }
    std::string Prefix() const;
    /// 将当前在线 game 列表同步到链路表；定时巡检也调用它补连意外断开的专线。
    /// 必须在 shard 0 Worker 线程调用。
    void Sync();

private:
    int                                group_{0};
    std::shared_ptr<GameLinkManager>   links_;
    std::shared_ptr<gb::ServiceDirectory> directory_;
};

class DbDiscovery
{
public:
    DbDiscovery();
    ~DbDiscovery();

    /// 建立 watch 并拉取一次全量；失败返回 false 并填 err。
    bool Start(std::string& err);
    /// 取消 watch（清理阶段在主线程调用安全）；幂等。
    void Stop();

    std::string Prefix() const;
    /// 在线 db 实例号快照（任意线程可读）；目录未就绪或没有在线实例时返回空。
    std::vector<int> InstanceIds() const;

private:
    std::shared_ptr<gb::ServiceDirectory> directory_;
};

} // namespace gb::gateway
} // export
