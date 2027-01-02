module;
#include <exception>
#include <source_location>
#include <mutex>
#include <shared_mutex>

#include <vector>
#include <memory>
#include <functional>
#include <utility>
#include <cstdint>
#include <cstddef>
#include <stdexcept>
#include <asio.hpp>
#include <asio/error.hpp>
#include <atomic>
#include <algorithm>
#include <cassert>
#include <thread>
#include <array>
#include <unordered_set>
module gb.runtime.router;
import gb.base.log;
import gb.runtime.worker;
namespace gb
{

	void Router::RegisterWorker(ServiceWorkerType service_worker_type, WorkerWeakPtr worker)
	{
		route_table_.RegisterWorker(service_worker_type, worker);
	}

    void Router::SetServiceTypeResolver(std::function<ServiceWorkerType(uint32_t)> resolver)
    {
        route_table_.SetServiceTypeResolver(std::move(resolver));
    }

    void Router::SetRouteKeySelector(std::function<uint64_t(uint32_t, uint64_t)> selector)
    {
        std::lock_guard<std::shared_mutex> lock(strategy_mutex_);
        route_key_selector_ = std::move(selector);
    }

    void Router::SetWorkerIndexSelector(std::function<size_t(const std::vector<WorkerWeakPtr>&, uint32_t, uint64_t)> selector)
    {
        std::lock_guard<std::shared_mutex> lock(strategy_mutex_);
        worker_index_selector_ = std::move(selector);
    }

    void Router::AllowUnboundTypes(std::vector<uint32_t> types)
    {
        std::lock_guard<std::shared_mutex> lock(strategy_mutex_);
        unbound_types_ = std::move(types);
    }

    bool Router::IsUnboundAllowed(uint32_t message_type) const
    {
        auto frozen = frozen_strategy_.load(std::memory_order_acquire);
        if (frozen)
            return frozen->unbound_types.find(message_type) != frozen->unbound_types.end();
        std::shared_lock<std::shared_mutex> lock(strategy_mutex_);
        for (const uint32_t t : unbound_types_)
        {
            if (t == message_type)
                return true;
        }
        return false;
    }

    void Router::Freeze()
    {
        route_table_.Freeze();

        auto frozen = std::make_shared<FrozenStrategy>();
        {
            std::lock_guard<std::shared_mutex> lock(strategy_mutex_);
            frozen->route_key_selector    = route_key_selector_;
            frozen->worker_index_selector = worker_index_selector_;
            frozen->unbound_types.insert(unbound_types_.begin(), unbound_types_.end());
        }
        frozen_strategy_.store(frozen, std::memory_order_release);
    }

    WorkerWeakPtr Router::PickStatelessWorker(uint32_t message_type, uint64_t route_id) const
    {
        auto* workers = route_table_.GetWorkerRef(route_table_.ResolveServiceWorkerType(message_type));
        if (!workers || workers->empty())
            return {};
        return PickWorker(*workers, message_type, route_id);
    }

    WorkerWeakPtr Router::PickWorker(const std::vector<WorkerWeakPtr>& workers, uint32_t message_type, uint64 route_id) const
    {
        if (workers.empty())
            return {};

        auto frozen = frozen_strategy_.load(std::memory_order_acquire);
        if (frozen)
        {
            if (frozen->worker_index_selector)
            {
                size_t index = frozen->worker_index_selector(workers, message_type, route_id);
                if (index < workers.size())
                    return workers[index];
                return {};
            }
            uint64_t route_key = frozen->route_key_selector
                ? frozen->route_key_selector(message_type, route_id)
                : route_id;
            return workers[gb::ShardIndexOf(route_key, workers.size())];
        }

        std::function<size_t(const std::vector<WorkerWeakPtr>&, uint32_t, uint64_t)> worker_index_selector;
        std::function<uint64_t(uint32_t, uint64_t)> route_key_selector;
        {
            std::shared_lock<std::shared_mutex> lock(strategy_mutex_);
            worker_index_selector = worker_index_selector_;
            route_key_selector    = route_key_selector_;
        }

        if (worker_index_selector)
        {
            size_t index = worker_index_selector(workers, message_type, route_id);
            if (index < workers.size())
                return workers[index];
            return {};
        }

        uint64_t route_key = route_id;
        if (route_key_selector)
            route_key = route_key_selector(message_type, route_id);
        size_t index = gb::ShardIndexOf(route_key, workers.size());
        return workers[index];
    }

	WorkerExecutor Router::GetServiceExecutor(uint32_t message_type, uint64_t route_id) const
	{
		return GetExecutor(message_type, route_id);
	}

	WorkerExecutor Router::GetExecutor(uint32_t message_type, uint64_t user_unique_id) const
	{
		if (user_unique_id == 0)
		{
			auto main_worker = WorkerManager::Instance()->GetMainWorker();
			if (main_worker)
			{
				auto executor = main_worker->GetExecutor();
				if (executor)
					return *executor;
				return WorkerExecutor::Worker(main_worker);
			}
			return {};
		}

		if (policy_ == Policy::Stateful)
		{
			uint32_t worker_index = entity_route_table_.Lookup(user_unique_id);
			if (worker_index != LockFreeRouteTable::kInvalidWorker)
			{
				auto worker = WorkerManager::Instance()->GetWorker(worker_index);
				if (worker)
				{
					auto executor = worker->GetExecutor();
					if (executor)
						return *executor;
					return WorkerExecutor::Worker(worker);
				}
				return {};
			}
			// 未绑定：仅入口类消息允许按 Stateless hash 兜底，其余直接丢
			if (!IsUnboundAllowed(message_type))
				return {};
		}

		// Policy::Stateless（或 Stateful 未绑定兜底）：纯 hash 路由
		auto target = PickStatelessWorker(message_type, user_unique_id).lock();
		if (!target)
			return {};

		auto executor = target->GetExecutor();
		if (executor)
			return *executor;
		return WorkerExecutor::Worker(target);
	}

    // ── 实体路由 ──────────────────────────────────────────────────

	size_t Router::ResolveWorkerIndex(uint32_t message_type, uint64_t user_unique_id) const
	{
		if (user_unique_id == 0)
			return 0; // 系统消息固定主线程 Worker

		if (policy_ == Policy::Stateful)
		{
			const uint32_t worker_index = entity_route_table_.Lookup(user_unique_id);
			if (worker_index != LockFreeRouteTable::kInvalidWorker)
				return worker_index;
			// 未绑定：仅入口类消息允许按 Stateless hash 兜底，其余丢弃
			if (!IsUnboundAllowed(message_type))
				return kInvalidWorkerIndex;
		}

		// Policy::Stateless（或 Stateful 未绑定兜底）：与 GetExecutor 同一套 hash 选 Worker
		auto target = PickStatelessWorker(message_type, user_unique_id).lock();
		if (!target)
			return kInvalidWorkerIndex;
		return target->GetIndex();
	}

	bool Router::ResolveTarget(uint32_t message_type, uint64_t user_unique_id,
	                           size_t& worker_index, WorkerExecutor& executor) const
	{
		worker_index = kInvalidWorkerIndex;
		executor     = WorkerExecutor{};
		if (user_unique_id == 0)
		{
			auto main_worker = WorkerManager::Instance()->GetMainWorker();
			if (!main_worker)
				return false;
			worker_index = 0;
			auto ex = main_worker->GetExecutor();
			executor = ex ? *ex : WorkerExecutor::Worker(main_worker);
			return executor.HasWorker();
		}
		if (policy_ == Policy::Stateful)
		{
			const uint32_t bound = entity_route_table_.Lookup(user_unique_id);
			if (bound != LockFreeRouteTable::kInvalidWorker)
			{
				auto worker = WorkerManager::Instance()->GetWorker(bound);
				if (!worker)
					return false;
				worker_index = bound;
				auto ex = worker->GetExecutor();
				executor = ex ? *ex : WorkerExecutor::Worker(worker);
				return executor.HasWorker();
			}
			if (!IsUnboundAllowed(message_type))
				return false;
		}
		auto target = PickStatelessWorker(message_type, user_unique_id).lock();
		if (!target)
			return false;
		worker_index = target->GetIndex();
		auto ex = target->GetExecutor();
		executor = ex ? *ex : WorkerExecutor::Worker(target);
		return executor.HasWorker();
	}

    void Router::BindSingleEntity(uint64_t entity_id, uint32_t worker_index)
    {
        entity_route_table_.BindSingle(entity_id, worker_index);
        entity_routes_dirty_ = true;
    }

    void Router::BindEntity(uint64_t entity_begin, uint64_t entity_end, uint32_t worker_index)
    {
        entity_route_table_.Bind(entity_begin, entity_end, worker_index);
        entity_routes_dirty_ = true;
    }

    void Router::UnbindEntity(uint64_t entity_id)
    {
        entity_route_table_.Unbind(entity_id);
        entity_routes_dirty_ = true;
    }

    void Router::SubmitBindSingle(uint64_t entity_id, uint32_t worker_index,
                                  std::function<void()> on_applied)
    {
        std::lock_guard<std::mutex> lock(entity_ops_mutex_);
        EntityOp op;
        op.kind         = EntityOp::Kind::BindSingle;
        op.entity_id    = entity_id;
        op.worker_index = worker_index;
        op.on_applied   = std::move(on_applied);
        pending_entity_ops_.push_back(std::move(op));
    }

    void Router::SubmitUnbind(uint64_t entity_id, std::function<void()> on_applied)
    {
        std::lock_guard<std::mutex> lock(entity_ops_mutex_);
        EntityOp op;
        op.kind       = EntityOp::Kind::Unbind;
        op.entity_id  = entity_id;
        op.on_applied = std::move(on_applied);
        pending_entity_ops_.push_back(std::move(op));
    }

    void Router::SubmitUnbindIf(uint64_t entity_id, uint32_t expected_worker_index,
                                std::function<void()> on_applied,
                                std::function<void()> on_skipped)
    {
        std::lock_guard<std::mutex> lock(entity_ops_mutex_);
        EntityOp op;
        op.kind                  = EntityOp::Kind::UnbindIf;
        op.entity_id             = entity_id;
        op.expected_worker_index = expected_worker_index;
        op.on_applied            = std::move(on_applied);
        op.on_skipped            = std::move(on_skipped);
        pending_entity_ops_.push_back(std::move(op));
    }

    void Router::FreezeEntityRoutes()
    {
        std::vector<EntityOp> ops;
        {
            std::lock_guard<std::mutex> lock(entity_ops_mutex_);
            ops.swap(pending_entity_ops_);
        }
        for (auto& op : ops)
        {
            switch (op.kind)
            {
                case EntityOp::Kind::BindSingle:
                    entity_route_table_.BindSingle(op.entity_id, op.worker_index);
                    break;
                case EntityOp::Kind::Unbind:
                    entity_route_table_.Unbind(op.entity_id);
                    break;
                case EntityOp::Kind::UnbindIf:
                    op.applied = entity_route_table_.UnbindIf(op.entity_id, op.expected_worker_index);
                    break;
            }
        }
        // 无变更时跳过快照发布（每帧调用，避免空转排序/分配）
        if (!ops.empty() || entity_routes_dirty_)
        {
            entity_route_table_.Freeze();
            entity_routes_dirty_ = false;
        }
        // 快照发布后再回调：回调里读路由一定能看到新绑定
        for (const auto& op : ops)
        {
            const auto& callback = op.applied ? op.on_applied : op.on_skipped;
            if (!callback)
                continue;
            try
            {
                callback();
            }
            catch (const std::exception& e)
            {
                gb::log::Error(std::source_location::current(), "Router: entity op callback failed: {}", e.what());
            }
            catch (...)
            {
                gb::log::Error(std::source_location::current(), "Router: entity op callback failed (unknown)");
            }
        }
    }
}
