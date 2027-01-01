// ============================================================================
// gb.middleware.etcd : directory — ServiceDirectory 线程安全服务目录快照
// ============================================================================
module;
#include <source_location>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

export module gb.middleware.etcd : directory;
import gb.base.define;
import gb.base.handoff;
import gb.base.log;
import gb.base.metrics;
import gb.base.misc;
import gb.net.base;
import :manager;
import :registry;
export {
// ============================================================================
// cpp_services/component/middleware/etcd/etcd-directory.cppm — 线程安全的 etcd 服务目录快照
//
// 与 gateway 的 GameDiscovery 同一套拉取流程：先 WatchPrefix，再 AsyncLs
// 补齐存量（每个 key 再 AsyncGet），之后 PUT / DELETE 事件增量合入。
// 区别在于本类是通用的：消费方（game 选同组 gate、db 选最闲 game）分布在
// 多个逻辑 Worker 线程，因此快照读写无锁（原子只读快照），任意 Worker 可并发读。
//
// 线程模型：
//   - Start / Stop / watch 回调：必须在同一个 Worker 线程（由 shard 0 驱动）
//   - 异步回调可能晚于 Stop / 析构到达：回调持有 Core 共享状态并按停止位直接忽略
//   - Instances()：任意线程可调用，读取原子快照（不持锁、不拷贝整表）
// ============================================================================


namespace gb
{

class ServiceDirectory
{
public:
    explicit ServiceDirectory(std::string prefix);
    ~ServiceDirectory();

    /// 建立 watch 并拉取一次全量；失败返回 false 并填 err。
    bool Start(std::string& err);
    /// 取消 watch 并清空快照；幂等。
    void Stop();

    const std::string& Prefix() const;
    bool               Started() const;

    /// 当前存活实例快照（按 group / service / instance 排序）。
    std::vector<ServiceInstance> Instances() const;
    /// 按服务名过滤；group < 0 表示不限组，否则只保留该组。
    std::vector<ServiceInstance> Instances(const std::string& service, int group = -1) const;

    /// 直接应用事件（与 etcd watch 等价；单测与手动刷新用，线程安全）。
    void ApplyPut(const std::string& key, const std::string& value);
    void ApplyDelete(const std::string& key);

private:
    struct Core;
    static void OnListed(const std::shared_ptr<Core>& core, int ec,
                         std::vector<std::string> keys);
    static void OnValue(const std::shared_ptr<Core>& core, const std::string& key,
                        int ec, std::string value);
    static void OnWatch(const std::shared_ptr<Core>& core, int64_t watch_id, int ec,
                        const std::vector<EtcdWatchEvent>& events);

    std::shared_ptr<Core> core_;
};

} // namespace gb
} // export
