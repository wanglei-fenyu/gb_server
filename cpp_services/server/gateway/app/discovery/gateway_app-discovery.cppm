// ============================================================================
// gb.server.gateway.app : discovery — GameDiscovery 在线 game 服务发现
// ============================================================================
module;
#include <cstdint>
#include <memory>
#include <vector>
#include <string>
#include <utility>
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
// server/gateway/app/discovery/gateway_app-discovery.cppm — etcd 发现同组 game 并同步链路表
//
// 数据来源：每个 game 启动时由 ServerApp::BootstrapServices 注册到 etcd 的组键
//   /<cluster>/groups/<group>/game/<instance> → ServiceInstance JSON（tcp_addr 为业务端口）
// 流程：Start() 先 watch 前缀，再 ls 一次补齐存量实例（保证不漏事件），
// 之后 PUT / DELETE 增量都经过 RegistryCache 合入，再 Sync 到 GameLinkManager。
// 线程模型：Start / Stop 与所有回调必须在同一 Worker 线程（gateway shard 0），
// cache_ 无锁；链路表本身另加锁，供其他分片的 Send / Has 并发读。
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
    ~GameDiscovery() { Stop(); }

    /// 建立 watch 并拉取一次全量列表；失败返回 false 并填 err。
    bool Start(std::string& err);
    /// 取消 watch（清理阶段在主线程调用安全）；幂等。
    void Stop();

    int         Group() const { return group_; }
    std::string Prefix() const;
    /// 将当前缓存的 game 列表同步到链路表；定时巡检也调用它补连意外断开的专线。
    /// 必须在 shard 0 Worker 线程调用。
    void Sync();

private:
    void OnListed(int ec, std::vector<std::string> keys);
    void OnValue(const std::string& key, int ec, std::string value);
    void OnWatch(int64_t watch_id, int ec,
                 const std::vector<gb::EtcdWatchEvent>& events);

    int                              group_{0};
    std::shared_ptr<GameLinkManager> links_;
    gb::RegistryCache                cache_;
    int64_t                          watch_id_{-1};
    bool                             started_{false};
};

} // namespace gb::gateway
} // export
