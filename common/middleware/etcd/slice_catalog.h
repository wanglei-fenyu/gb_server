#pragma once
// ============================================================================
// common/middleware/etcd/slice_catalog.h — 场景片归属目录的 etcd 快照
//
// 与 ServiceDirectory 同一套拉取流程（先 WatchPrefix，再 AsyncLs + AsyncGet
// 补齐存量），消费方是 game 的多个逻辑 Worker，因此快照读写加锁。
//
// 键：/gb/slices/<slice_id>（十进制），值为 SliceRoute JSON。
// 归属是持久业务状态，不挂 lease：scene 实例下线不会让片自动漂移，
// 需要迁移时显式改这个键即可。
// ============================================================================
#include "middleware/etcd/etcd_manager.h"
#include "middleware/etcd/slice_directory.h"

#include <cstdint>
#include <mutex>
#include <string>

namespace gb
{

class SliceCatalog
{
public:
    explicit SliceCatalog(std::string prefix = gb::SliceDirectory::kKeyPrefix);
    ~SliceCatalog();

    /// 建立 watch 并拉一次全量；失败返回 false 并填 err。
    bool Start(std::string& err);
    /// 取消 watch 并清空快照；幂等。
    void Stop();

    const std::string& Prefix() const { return prefix_; }
    bool               Started() const { return started_; }

    /// 查片归属；未登记返回 false。
    bool Lookup(uint64_t slice_id, SliceRoute& out) const;
    size_t Size() const;

    /// 首次分配后登记归属（异步写 etcd，回调只记日志）；本地快照立即生效，
    /// 同一片在不同 game 分片上由确定性取模算出同一实例，不会写冲突。
    bool Register(uint64_t slice_id, const SceneCandidate& target, uint64_t epoch);

    /// 直接应用事件（与 etcd watch 等价；单测与手动刷新用，线程安全）。
    void ApplyPut(const std::string& key, const std::string& value);
    void ApplyDelete(const std::string& key);

private:
    void OnListed(int ec, std::vector<std::string> keys);
    void OnValue(const std::string& key, int ec, std::string value);
    void OnWatch(int64_t watch_id, int ec, const std::vector<EtcdWatchEvent>& events);

    std::string      prefix_;
    SliceDirectory   cache_; // 只在持锁时访问
    mutable std::mutex mutex_;
    int64_t          watch_id_{-1};
    bool             started_{false};
};

} // namespace gb
