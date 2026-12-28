#include "middleware/etcd/slice_catalog.h"

#include "log/log.h"

namespace gb
{

SliceCatalog::SliceCatalog(std::string prefix) : prefix_(std::move(prefix)) {}

SliceCatalog::~SliceCatalog()
{
    Stop();
}

bool SliceCatalog::Start(std::string& err)
{
    if (started_)
        return true;
    if (prefix_.empty())
    {
        err = "slice_catalog: 前缀为空";
        return false;
    }
    auto* etcd = EtcdManager::Instance();
    if (!etcd->IsConnected())
    {
        err = "etcd 未连接，无法发现片归属 " + prefix_;
        return false;
    }
    watch_id_ = etcd->WatchPrefix(
        prefix_,
        [this](int64_t id, int ec, const std::vector<EtcdWatchEvent>& events) {
            OnWatch(id, ec, events);
        });
    if (watch_id_ <= 0)
    {
        err = "watch " + prefix_ + " 失败";
        return false;
    }
    started_ = true;
    etcd->AsyncLs(prefix_, [this](int ec, std::vector<std::string> keys) {
        OnListed(ec, std::move(keys));
    });
    LOG_INFO("SliceCatalog: watching {}", prefix_);
    return true;
}

void SliceCatalog::Stop()
{
    if (!started_ && watch_id_ <= 0)
        return;
    started_ = false;
    if (watch_id_ > 0)
    {
        EtcdManager::Instance()->CancelWatch(watch_id_);
        watch_id_ = -1;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    cache_.Clear();
}

bool SliceCatalog::Lookup(uint64_t slice_id, SliceRoute& out) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    const SliceRoute* found = cache_.Lookup(slice_id);
    if (!found)
        return false;
    out = *found;
    return true;
}

size_t SliceCatalog::Size() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return cache_.Size();
}

bool SliceCatalog::Register(uint64_t slice_id, const SceneCandidate& target, uint64_t epoch)
{
    if (slice_id == 0 || target.instance <= 0 || target.kcp_addr.empty())
        return false;
    SliceRoute route;
    route.slice_id       = slice_id;
    route.scene_instance = target.instance;
    route.kcp_addr       = target.kcp_addr;
    route.epoch          = epoch;
    std::string json;
    if (!SliceDirectory::Encode(route, json))
        return false;

    const std::string key = SliceDirectory::Key(slice_id);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        cache_.ApplyPut(key, json);
    }
    EtcdManager::Instance()->AsyncPut(key, json, [key](int code) {
        if (code != 0)
            LOG_ERROR("SliceCatalog: put {} failed code={}", key, code);
    });
    LOG_INFO("SliceCatalog: slice={} -> scene[{}] kcp={} epoch={}", slice_id,
             target.instance, target.kcp_addr, epoch);
    return true;
}

void SliceCatalog::ApplyPut(const std::string& key, const std::string& value)
{
    std::lock_guard<std::mutex> lock(mutex_);
    cache_.ApplyPut(key, value);
}

void SliceCatalog::ApplyDelete(const std::string& key)
{
    std::lock_guard<std::mutex> lock(mutex_);
    cache_.ApplyDelete(key);
}

void SliceCatalog::OnListed(int ec, std::vector<std::string> keys)
{
    if (!started_)
        return;
    if (ec != 0)
    {
        LOG_WARN("SliceCatalog: ls {} failed code={}（后续仅依赖 watch 事件）", prefix_, ec);
        return;
    }
    auto* etcd = EtcdManager::Instance();
    for (const auto& key : keys)
    {
        etcd->AsyncGet(key, [this, key](int code, std::string value) {
            OnValue(key, code, std::move(value));
        });
    }
}

void SliceCatalog::OnValue(const std::string& key, int ec, std::string value)
{
    if (!started_)
        return;
    if (ec == 0)
        ApplyPut(key, value);
    else
        ApplyDelete(key);
}

void SliceCatalog::OnWatch(int64_t watch_id, int ec,
                           const std::vector<EtcdWatchEvent>& events)
{
    if (!started_ || watch_id != watch_id_)
        return;
    if (ec != 0)
    {
        LOG_WARN("SliceCatalog: watch {} 结束 code={}（目录保持现有快照）", watch_id, ec);
        return;
    }
    if (events.empty())
        return;
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& ev : events)
    {
        if (ev.type == EtcdEventType::Put)
            cache_.ApplyPut(ev.key, ev.value);
        else if (ev.type == EtcdEventType::Delete)
            cache_.ApplyDelete(ev.key);
    }
}

} // namespace gb
