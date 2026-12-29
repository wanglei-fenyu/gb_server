// ============================================================================
// gb.runtime.router — 头文件合并模块（S7）
// 源：common/network/router/lock_free_route_table.h, common/network/router/route_table.h, common/network/router/router.h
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
#include <array>
#include <functional>
#include <mutex>
#include <shared_mutex>
#include <unordered_set>

export module gb.runtime.router;
export import gb.base.log;
export import gb.runtime.worker;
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
                break;
            }
        }
    }

    /// 冻结：排序 pending_ → 创建只读快照 → 原子 swap → 回收旧快照
    void Freeze()
    {
        assert(std::this_thread::get_id() == main_thread_id_);

        // 排序 & 合并重叠（防御性：正常 Bind 不应产生重叠）
        std::sort(pending_->begin(), pending_->end(),
            [](const Entry& a, const Entry& b) { return a.begin < b.begin; });

        auto snapshot = std::make_shared<Table>();
        for (auto& e : *pending_)
        {
            if (!snapshot->empty() && snapshot->back().end > e.begin)
            {
                // 合并重叠：后插入的条目覆盖先前的 worker_index
                snapshot->back().worker_index = e.worker_index;
                if (snapshot->back().end < e.end)
                    snapshot->back().end = e.end;
            }
            else
            {
                snapshot->push_back(e);
            }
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
    std::unique_ptr<Table>                 pending_;        // 写缓冲区（主线程独占）
    std::atomic<std::shared_ptr<Table>>    current_{nullptr}; // 只读快照（任意线程安全读取）
    std::thread::id                        main_thread_id_; // 主线程 ID（断言用）
};

}

namespace gb
{

	enum MessageIntervalRange
	{
		MIR_Range = 10000
	};


	struct RouteTable
	{
        void RegisterWorker(ServiceWorkerType service_worker_type, WorkerWeakPtr worker)
		{
			if (service_worker_type >= workers_.size())
			{
				return;
			}
            std::lock_guard<std::mutex> lock(mutex_);
			workers_[service_worker_type].push_back(worker);
        }


		void SetServiceTypeResolver(std::function<ServiceWorkerType(uint32_t)> resolver)
		{
            std::lock_guard<std::mutex> lock(mutex_);
            service_type_resolver_ = std::move(resolver);
		}

		/// 将所有可变数据快照为不可变原子指针 —— 之后 GetWorker / ResolveServiceWorkerType 零锁零拷贝。
		/// 必须在所有 RegisterWorker / SetServiceTypeResolver 之后、任何消息分发之前调用。
		/// 冻结前的读取仍然可用（走旧的 mutex 路径）。
		void Freeze()
		{
			auto snapshot = std::make_shared<FrozenSnapshot>();
			{
				std::lock_guard<std::mutex> lock(mutex_);
				if (service_type_resolver_)
					snapshot->resolver = service_type_resolver_;
				for (size_t i = 0; i < workers_.size(); ++i)
				{
					if (!workers_[i].empty())
						snapshot->workers[i] = std::make_shared<const std::vector<WorkerWeakPtr>>(workers_[i]);
				}
			}
			frozen_.store(snapshot, std::memory_order_release);
		}

		bool IsFrozen() const
		{
			return frozen_.load(std::memory_order_acquire) != nullptr;
		}

		std::vector<WorkerWeakPtr> GetWorker(ServiceWorkerType service_worker_type) const
		{
			auto frozen = frozen_.load(std::memory_order_acquire);
			if (frozen && service_worker_type < SWT_Count)
			{
				auto& ptr = frozen->workers[service_worker_type];
				if (ptr) return *ptr;
				return {};
			}
			if (service_worker_type >= workers_.size())
			{
				return {};
			}
            std::lock_guard<std::mutex> lock(mutex_);
			return workers_[service_worker_type];
		}

		/// 零拷贝版本 —— 仅在冻结后可用。返回内部指针，无任何分配。
		const std::vector<WorkerWeakPtr>* GetWorkerRef(ServiceWorkerType service_worker_type) const
		{
			auto frozen = frozen_.load(std::memory_order_acquire);
			if (frozen && service_worker_type < SWT_Count)
				return frozen->workers[service_worker_type].get();
			return nullptr;
		}

		ServiceWorkerType ResolveServiceWorkerType(uint32_t message_type) const
		{
			auto frozen = frozen_.load(std::memory_order_acquire);
			if (frozen && frozen->resolver)
				return frozen->resolver(message_type);
            std::function<ServiceWorkerType(uint32_t)> resolver;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                resolver = service_type_resolver_;
            }
            if (resolver)
                return resolver(message_type);
			// 不再有默认的 % 10000 映射 —— 所有未显式设置 resolver 的消息统一走 Normal Worker。
			// 需要 AI/Navigation 路由的服务必须通过 SetServiceTypeResolver 设置显式映射。
			return SWT_Normal;
		}

	private:
		/// 不可变快照 —— Freeze() 后通过 atomic 指针发布，生命周期为进程级别（永不释放）
		struct FrozenSnapshot
		{
			std::function<ServiceWorkerType(uint32_t)> resolver;
			std::array<std::shared_ptr<const std::vector<WorkerWeakPtr>>, SWT_Count> workers;
		};

	private:
        mutable std::mutex                               mutex_;
        std::function<ServiceWorkerType(uint32_t)>    service_type_resolver_;
        std::array<std::vector<WorkerWeakPtr>, SWT_Count> workers_;

		/// 冻结后的只读快照（冻结前为 nullptr）
		std::atomic<std::shared_ptr<const FrozenSnapshot>> frozen_{nullptr};
	};

}

namespace gb
{

	class Router
	{
	public:
		enum class Policy : uint8_t {
			Stateful,   // 实体路由（user_unique_id 精确绑定）：Scene Server 等有状态服务器
			Stateless,  // hash 路由：Gateway Server 等无状态服务器
		};

		/// 设置路由策略（必须在所有 RegisterWorker 之前调用）
		void SetPolicy(Policy p) { policy_ = p; }
		Policy GetPolicy() const { return policy_; }

		void RegisterWorker(ServiceWorkerType service_worker_type, WorkerWeakPtr worker);
		void SetServiceTypeResolver(std::function<ServiceWorkerType(uint32_t)> resolver);
		void SetRouteKeySelector(std::function<uint64_t(uint32_t, uint64_t)> selector);
		void SetWorkerIndexSelector(std::function<size_t(const std::vector<WorkerWeakPtr>&, uint32_t, uint64_t)> selector);

		/// Stateful 下「尚未绑定实体」也允许按 Stateless hash 落片的入口消息类型
		/// （如进场景请求：先落到任意 Worker，由处理器按消息体 scene_id 转给场景 Owner）。
		/// 其余未绑定消息仍直接丢弃；须在 Freeze() 之前调用。
		void AllowUnboundTypes(std::vector<uint32_t> types);
		bool IsUnboundAllowed(uint32_t message_type) const;

		void Freeze();

		/// 统一路由入口：
		///   user_unique_id == 0：系统消息（etcd 等）→ main_worker_（主线程）
		///   user_unique_id != 0：
		///     - Policy::Stateful：查 entity_route_table_（user_unique_id 精确路由）；
		///       未命中时仅 AllowUnboundTypes 登记的入口消息按 hash 兜底，其余丢弃
		///     - Policy::Stateless：纯 hash 路由
		///   路由失败 → 返回空 executor，消息丢弃
		WorkerExecutor GetExecutor(uint32_t message_type, uint64_t user_unique_id) const;

		/// 无法路由到 Worker 时的返回值。
		static constexpr size_t kInvalidWorkerIndex = static_cast<size_t>(-1);

		/// 解析消息归属的 Worker 下标（0 = 主线程；1..N = Normal Worker）；
		/// 与 GetExecutor 使用同一套策略，供 NetworkManager 按 Worker 取处理器表。
		size_t ResolveWorkerIndex(uint32_t message_type, uint64_t user_unique_id) const;

		/// 兼容旧接口，内部转发到 GetExecutor
		WorkerExecutor GetServiceExecutor(uint32_t message_type, uint64_t route_id) const;

		// ── 实体路由（Stateful 策略专用） ──────────────────────

		/// 绑定单个实体到指定 Worker（主线程调用）。
		void BindSingleEntity(uint64_t entity_id, uint32_t worker_index);

		/// 绑定区间到指定 Worker（主线程调用）。
		void BindEntity(uint64_t entity_begin, uint64_t entity_end, uint32_t worker_index);

		/// 解绑单例实体（主线程调用）。
		void UnbindEntity(uint64_t entity_id);

		/// 运行期绑定入口（任意线程可调）：进队后由主线程下一帧 FreezeEntityRoutes 应用。
		/// on_applied 在快照发布后于主线程执行，调用时新绑定已对路由查找生效。
		void SubmitBindSingle(uint64_t entity_id, uint32_t worker_index,
		                      std::function<void()> on_applied = {});
		void SubmitUnbind(uint64_t entity_id, std::function<void()> on_applied = {});

		/// 冻结实体路由表（主线程每帧调用）：排干提交队列 → 应用 → 发布快照 → 回调。
		void FreezeEntityRoutes();

		/// 获取实体路由表引用（供外部调试/监控）。
		const LockFreeRouteTable& GetEntityRouteTable() const { return entity_route_table_; }

	private:
		WorkerWeakPtr PickWorker(const std::vector<WorkerWeakPtr>& workers, uint32_t message_type, uint64_t route_id) const;
		/// Stateless 路径选 Worker（Stateful 未绑定兜底也复用它）；失败返回空。
		WorkerWeakPtr PickStatelessWorker(uint32_t message_type, uint64_t route_id) const;

		struct EntityOp {
			enum class Kind : uint8_t { BindSingle, Unbind };
			Kind                 kind{Kind::BindSingle};
			uint64_t             entity_id{0};
			uint32_t             worker_index{0};
			std::function<void()> on_applied;
		};

		struct FrozenStrategy {
			std::function<uint64_t(uint32_t, uint64_t)> route_key_selector;
			std::function<size_t(const std::vector<WorkerWeakPtr>&, uint32_t, uint64_t)> worker_index_selector;
			std::unordered_set<uint32_t> unbound_types;
		};

	private:
		Policy policy_ = Policy::Stateless;

		RouteTable route_table_;
		mutable std::shared_mutex                       strategy_mutex_;
		std::function<uint64_t(uint32_t, uint64_t)>  route_key_selector_;
		std::function<size_t(const std::vector<WorkerWeakPtr>&, uint32_t, uint64_t)> worker_index_selector_;
		std::vector<uint32_t>                           unbound_types_;

		LockFreeRouteTable entity_route_table_;
		std::atomic<std::shared_ptr<const FrozenStrategy>> frozen_strategy_{nullptr};
		/// 运行期绑定队列：任意线程 Submit，主线程 FreezeEntityRoutes 排干
		std::mutex                entity_ops_mutex_;
		std::vector<EntityOp>     pending_entity_ops_;
		/// 主线程独占的脏标记：直接 Bind/Unbind 后置位，冻结后清除
		bool                      entity_routes_dirty_{false};
	};

}
} // export
