// ============================================================================
// gb.runtime.router : facade — Router 路由门面（Policy/绑定/冻结）
// ============================================================================
module;
#include <cstdint>
#include <vector>
#include <atomic>
#include <memory>
#include <functional>
#include <mutex>
#include <shared_mutex>
#include <unordered_set>

export module gb.runtime.router : facade;
import gb.base.log;
import gb.runtime.worker;
import :lock_free_table;
import :route_table;
export {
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
		///     - Policy::Stateless：64 位混合哈希后取模路由
		///   路由失败 → 返回空 executor，消息丢弃
		WorkerExecutor GetExecutor(uint32_t message_type, uint64_t user_unique_id) const;

		/// 无法路由到 Worker 时的返回值。
		static constexpr size_t kInvalidWorkerIndex = static_cast<size_t>(-1);

		/// 解析消息归属的 Worker 下标（0 = 主线程；1..N = Normal Worker）；
		/// 与 GetExecutor 使用同一套策略，供 NetworkManager 按 Worker 取处理器表。
		size_t ResolveWorkerIndex(uint32_t message_type, uint64_t user_unique_id) const;

		/// 一次解析得到目标 Worker 下标与执行器（同一次路由决策，供 NetworkManager
		/// 同时确定处理器槽位与投递目标，避免两次解析之间绑定/策略变化造成串槽）。
		/// 返回 false 表示消息不可路由。
		bool ResolveTarget(uint32_t message_type, uint64_t user_unique_id,
		                   size_t& worker_index, WorkerExecutor& executor) const;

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
		/// 条件解绑：Freeze 时仅当实体当前（待发布表）绑定到 expected_worker_index 才解绑，
		/// 否则跳过。on_applied 只在确实解绑后执行，on_skipped 只在跳过时执行。
		/// 场景离开/离线/超时用它避免旧 Worker 解绑已归新 Worker 的实体。
		void SubmitUnbindIf(uint64_t entity_id, uint32_t expected_worker_index,
		                    std::function<void()> on_applied = {},
		                    std::function<void()> on_skipped = {});

		/// 冻结实体路由表（主线程每帧调用）：排干提交队列 → 应用 → 发布快照 → 回调。
		void FreezeEntityRoutes();

		/// 实体当前绑定的 Worker 下标；未绑定返回 LockFreeRouteTable::kInvalidWorker。
		uint32_t LookupEntityWorker(uint64_t entity_id) const { return entity_route_table_.Lookup(entity_id); }

		/// 获取实体路由表引用（供外部调试/监控）。
		const LockFreeRouteTable& GetEntityRouteTable() const { return entity_route_table_; }

	private:
		WorkerWeakPtr PickWorker(const std::vector<WorkerWeakPtr>& workers, uint32_t message_type, uint64_t route_id) const;
		/// Stateless 路径选 Worker（Stateful 未绑定兜底也复用它）；失败返回空。
		WorkerWeakPtr PickStatelessWorker(uint32_t message_type, uint64_t route_id) const;

		struct EntityOp {
			enum class Kind : uint8_t { BindSingle, Unbind, UnbindIf };
			Kind                 kind{Kind::BindSingle};
			uint64_t             entity_id{0};
			uint32_t             worker_index{0};
			uint32_t             expected_worker_index{0};
			std::function<void()> on_applied;
			std::function<void()> on_skipped;
			bool                 applied{true};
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
