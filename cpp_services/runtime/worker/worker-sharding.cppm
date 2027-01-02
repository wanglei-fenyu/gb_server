// ============================================================================
// gb.runtime.worker : sharding — 多逻辑 Worker 分片约定
//   ShardIndexOf / ShardWorkerIndex / ShardSet<T> / kMaxShardWorkers
// ============================================================================
module;
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

export module gb.runtime.worker : sharding;
export {
// ============================================================================
// sharding — 多逻辑 Worker 分片约定的公共定义（gb.runtime.worker : sharding）
//
// 所有 C++ 服务共用同一套约定（不依赖具体服务）：
//   - 每个服务进程按 config.yml 的 worker.<service> 创建 N 个 Normal Worker
//     （默认 1，范围 1..64），Worker 下标 1..N；主线程 Worker 下标 0 只处理
//     user_unique_id == 0 的系统消息与框架任务。
//   - 分片编号（shard）从 0 开始，对应 Worker 下标 shard + 1。
//   - 同一个 key（玩家 ID / 实体 ID）经 ShardIndexOf 始终落到同一片；
//     先做 64 位雪崩混合再取模，避免 Snowflake 等低 10 位恒为 0 的 ID
//     在 % N 下全部退化到同一个 Worker。
//   - 业务状态按片独立持有，热路径无需加锁。
// ============================================================================

namespace gb
{

/// 单个服务允许的最大 Normal Worker 数（与 config.yml worker 段校验一致）。
inline constexpr size_t kMaxShardWorkers = 64;
/// 槽位数：0 = 主线程槽位，1..64 = Normal Worker 槽位（用于处理器表/订阅槽位）。
inline constexpr size_t kMaxWorkerSlots = kMaxShardWorkers + 1;

/// 64 位雪崩混合（SplitMix64 finalizer）：把高位差异扩散到低位后再取模。
inline uint64_t MixShardKey(uint64_t key)
{
    key += 0x9e3779b97f4a7c15ULL;
    key = (key ^ (key >> 30)) * 0xbf58476d1ce4e5b9ULL;
    key = (key ^ (key >> 27)) * 0x94d049bb133111ebULL;
    return key ^ (key >> 31);
}

/// 按 key 计算分片编号（0..count-1）；count == 0 时返回 0。
inline size_t ShardIndexOf(uint64_t key, size_t count)
{
    return count == 0 ? 0 : static_cast<size_t>(MixShardKey(key) % count);
}

/// 按 key 计算归属的 Worker 下标（1..count，与 Worker::GetIndex() 一致）。
/// count == 0（没有 Normal Worker）返回 0，表示主线程 Worker。
inline size_t ShardWorkerIndex(uint64_t key, size_t count)
{
    return count == 0 ? 0 : ShardIndexOf(key, count) + 1;
}

/// 每片一个业务对象的分片集合：每片独立持有状态模块，只有所属 Worker 线程访问。
template<typename T>
class ShardSet
{
public:
    using Factory = std::function<std::shared_ptr<T>(size_t shard, size_t count)>;

    ShardSet() = default;

    /// 构造 count 片；factory(shard, count) 为每片创建独立对象。
    void Build(size_t count, Factory factory)
    {
        shards_.clear();
        shards_.reserve(count);
        for (size_t i = 0; i < count; ++i)
            shards_.push_back(factory ? factory(i, count) : nullptr);
    }

    size_t Size() const { return shards_.size(); }
    bool   Empty() const { return shards_.empty(); }

    /// 按分片编号（0-based）取。
    std::shared_ptr<T> At(size_t shard) const
    {
        return shard < shards_.size() ? shards_[shard] : nullptr;
    }

    /// 按 Worker 下标（1..N；0 表示主线程）取；主线程或越界返回 nullptr。
    std::shared_ptr<T> AtWorkerIndex(size_t worker_index) const
    {
        return worker_index == 0 ? nullptr : At(worker_index - 1);
    }

    /// 遍历所有分片（跳过空片）。
    template<typename Fn>
    void ForEach(Fn&& fn) const
    {
        for (auto& shard : shards_)
        {
            if (shard)
                fn(shard);
        }
    }

    void Clear() { shards_.clear(); }

private:
    std::vector<std::shared_ptr<T>> shards_;
};

} // namespace gb
} // export
