// ============================================================================
// gb.runtime.router : lock_free_table — LockFreeRouteTable 无锁双缓冲实体路由表
// ============================================================================
module;
#include <utility>
#include <cstdint>
#include <vector>
#include <atomic>
#include <algorithm>
#include <cassert>
#include <memory>
#include <thread>

export module gb.runtime.router : lock_free_table;
import gb.base.log;
import gb.runtime.worker;
export {
namespace gb {

/// 无锁路由表 —— 双缓冲 + 排序向量 + 二分查找
///
/// 职责
///   将 entity_id (uint64_t) 映射到目标 Worker 索引。
///   读端（IO / Worker 线程）：load atomic → 二分查找，无锁、无等待。
///   写端（主线程独占）：修改 pending_，Freeze() 时排序 → 原子 swap。
///
/// 约束
///   区间不可重叠（entity_id 唯一属于一个 Worker）。
///   若 Bind 的区间与已有区间重叠，则覆盖重叠部分。
///   Bind(单例) → 区间 [entity_id, entity_id+1)。
///
class LockFreeRouteTable
{
public:
    static constexpr uint32_t kInvalidWorker = UINT32_MAX;

    struct Entry
    {
        uint64_t begin{0};          // 包含（闭区间起点）
        uint64_t end{0};            // 不包含（开区间终点）
        uint32_t worker_index{kInvalidWorker};
    };

    using Table = std::vector<Entry>;

public:
    LockFreeRouteTable()
        : pending_(std::make_unique<Table>())
        , main_thread_id_(std::this_thread::get_id())
    {
        current_.store(nullptr, std::memory_order_release);
    }

    ~LockFreeRouteTable() = default;

    // ── 写端（必须在主线程调用） ──────────────────────────────

    /// 绑定单个 entity_id 到指定 Worker。
    void BindSingle(uint64_t entity_id, uint32_t worker_index)
    {
        Bind(entity_id, entity_id + 1, worker_index);
    }

    /// 绑定区间 [entity_begin, entity_end) 到指定 Worker。
    /// 与已有区间重叠的部分将被覆盖。
    void Bind(uint64_t entity_begin, uint64_t entity_end, uint32_t worker_index)
    {
        assert(std::this_thread::get_id() == main_thread_id_);
        if (entity_begin >= entity_end)
            return;

        auto& vec = *pending_;

        // insert / erase 会使迭代器失效，完全包围拆分后必须重新扫描
        bool restart = true;
        while (restart)
        {
            restart = false;
            for (auto it = vec.begin(); it != vec.end(); )
            {
                if (it->end <= entity_begin || it->begin >= entity_end)
                {
                    // 不重叠
                    ++it;
                    continue;
                }

                if (it->begin < entity_begin && it->end > entity_end)
                {
                    // 完全包围：拆分为左右两段
                    // 必须先保存右段结束位置，it->end 随后会被修改
                    uint64_t right_end  = it->end;
                    uint64_t right_begin = entity_end;
                    it->end = entity_begin;
                    vec.insert(it + 1, Entry{right_begin, right_end, it->worker_index});
                    // insert 后所有迭代器失效，重新扫描以处理剩余重叠
                    restart = true;
                    break;
                }

                if (it->begin < entity_begin)
                {
                    // 左截断
                    it->end = entity_begin;
                    ++it;
                }
                else if (it->end > entity_end)
                {
                    // 右截断
                    it->begin = entity_end;
                    ++it;
                }
                else
                {
                    // 完全包含在新区间内 → 删除
                    it = vec.erase(it);
                }
            }
        }

        vec.push_back(Entry{entity_begin, entity_end, worker_index});
    }

    /// 解除单例 entity_id 的绑定（移除包含此 ID 的区间）
    void Unbind(uint64_t entity_id)
    {
        assert(std::this_thread::get_id() == main_thread_id_);
        auto& vec = *pending_;
        for (auto it = vec.begin(); it != vec.end(); ++it)
        {
            if (entity_id >= it->begin && entity_id < it->end)
            {
                EraseEntry(vec, it, entity_id);
                break;
            }
        }
    }

    /// 条件解除单例绑定：仅当 entity_id 在待发布表里仍绑定到 expected_worker 时移除。
    /// 必须在主线程调用（与 Bind/Unbind 同一写端）；返回是否实际解除。
    /// 用于运行期清理：旧 Worker 的离开/超时不能解绑已归新 Worker 的实体。
    bool UnbindIf(uint64_t entity_id, uint32_t expected_worker)
    {
        assert(std::this_thread::get_id() == main_thread_id_);
        auto& vec = *pending_;
        for (auto it = vec.begin(); it != vec.end(); ++it)
        {
            if (entity_id >= it->begin && entity_id < it->end)
            {
                if (it->worker_index != expected_worker)
                    return false;
                EraseEntry(vec, it, entity_id);
                return true;
            }
        }
        return false;
    }

    /// 冻结：排序 pending_ → 创建只读快照 → 原子 swap → 回收旧快照
    void Freeze()
    {
        assert(std::this_thread::get_id() == main_thread_id_);

        // 排序 & 合并重叠（防御性：正常 Bind 不应产生重叠）
        std::sort(pending_->begin(), pending_->end(),
            [](const Entry& a, const Entry& b) { return a.begin < b.begin; });

        auto snapshot = std::make_shared<Table>();
        snapshot->reserve(pending_->size());
        for (auto& e : *pending_)
        {
            // Bind/Unbind 已保证 pending_ 内区间互不重叠；这里排序后直接发布。
            // 不再做“整段覆盖”式合并（那会把前一条目的未重叠部分也改掉）。
            assert(snapshot->empty() || snapshot->back().end <= e.begin);
            snapshot->push_back(e);
        }

        // 原子发布新快照：仍在读旧快照的线程持有 shared_ptr 局部副本，旧表自动延迟回收，
        // 不再依赖“延迟一代”假设（读线程被抢占超过两帧也不会 UAF）。
        current_.store(std::move(snapshot), std::memory_order_release);
    }

    // ── 读端（任意线程，无锁） ──────────────────────────────────

    /// 查找 entity_id 所属的 Worker 索引。
    /// 返回 kInvalidWorker 表示未找到。
    uint32_t Lookup(uint64_t entity_id) const noexcept
    {
        // 持有 shared_ptr 局部副本，保证整个查找期间快照不被释放
        std::shared_ptr<Table> table = current_.load(std::memory_order_acquire);
        if (!table || table->empty())
            return kInvalidWorker;

        // 二分查找最后一个 begin <= entity_id 的条目
        auto it = std::upper_bound(table->begin(), table->end(), entity_id,
            [](uint64_t val, const Entry& e) { return val < e.begin; });

        if (it == table->begin())
            return kInvalidWorker;

        --it;
        if (entity_id >= it->begin && entity_id < it->end)
            return it->worker_index;

        return kInvalidWorker;
    }

    /// 当前快照是否为空（读端辅助，非线程安全 — 仅用于调试/监控）
    bool IsEmpty() const noexcept
    {
        std::shared_ptr<Table> table = current_.load(std::memory_order_acquire);
        return !table || table->empty();
    }

private:
    /// 从待发布表移除 entity_id（必要时拆分区间）。
    static void EraseEntry(Table& vec, Table::iterator it, uint64_t entity_id)
    {
        if (it->begin == entity_id && it->end == entity_id + 1)
        {
            vec.erase(it);
        }
        else if (it->begin == entity_id)
        {
            it->begin = entity_id + 1;
        }
        else if (it->end == entity_id + 1)
        {
            it->end = entity_id;
        }
        else
        {
            // 在中间：拆分成两段
            uint64_t right_begin = entity_id + 1;
            uint64_t right_end   = it->end;
            it->end = entity_id;
            vec.insert(it + 1, Entry{right_begin, right_end, it->worker_index});
        }
    }

    std::unique_ptr<Table>                 pending_;        // 写缓冲区（主线程独占）
    std::atomic<std::shared_ptr<Table>>    current_{nullptr}; // 只读快照（任意线程安全读取）
    std::thread::id                        main_thread_id_; // 主线程 ID（断言用）
};

}
} // export
