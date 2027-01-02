// ============================================================================
// gb.middleware.nats : dispatch — 分片订阅处理器表与 Worker 解析
// ============================================================================
module;
#include <asio.hpp>
#include <array>
#include <unordered_map>
#include <memory>
#include <mutex>
#include <functional>
#include <string>
#include <vector>
#include <cstdint>

export module gb.middleware.nats : dispatch;
import gb.base.log;
import gb.base.metrics;
import gb.base.misc;
import gb.base.msgpack;
import gb.base.timer;
import gb.base.trace;
import gb.net.io;
import gb.base.proto_fwd;
import :types;
export {
// ============================================================================
// cpp_services/component/middleware/nats/nats-dispatch.cppm — NATS 分片订阅的分发骨架
//
// 三层职责严格分开，TCP 与 NATS 共用后两层：
//   1. 主题（NATS）：负责「从哪来、走队列组还是广播、发给哪个实例」；
//   2. 选线程：唯一决策者是 Router::ResolveWorkerIndex(type, uid)，
//      天然支持 Stateless 混合哈希分片 / Stateful 实体表 / 系统消息主线程 / 未绑定丢弃；
//   3. 查回调：进入目标 Worker 线程后，按 meta.type 在该线程槽位的
//      「编号 → 回调」表里二次分发，与 NetworkManager::FindListenFunction 同构。
//
// 因此「一个主题承载多种消息」不需要新增主题或订阅：
//   主题只挂一个框架统一生成的分发入口（每 Worker 槽位一个），
//   入口内部读显式的 type 表；加一种消息只是往表里登记一行。
//
// 请求/回复边界：入站 Msg / Request 走上面三层；Response 属于请求-回复链路，
// 由一次性 inbox（OnNatsInboxMsg）直接唤醒发起方，不进 type 表。
// ============================================================================


namespace gb {/// 单个分片订阅（主题）的处理器表：Worker 槽位 × 消息编号 → 回调。
/// 槽位 0 是主线程槽位，同时也是所有 Worker 的全局兜底表。
/// 对外只暴露「每槽位一个入口函数」，符合 NatsShardSub::slots[wi] 的形状。
class NatsShardHandlerTable
{
public:
    using HandlerPtr = std::shared_ptr<NatsHandler>;

    /// 登记某槽位的某编号处理器（一个主题多个消息编号用这个）。
    /// 同槽位同编号重复登记时后者覆盖前者。
    void RegisterType(size_t worker_index, uint32_t message_type, NatsHandler handler);

    /// 登记某槽位的默认处理器（兼容老接口 RegisterShardSlot：一个主题一个回调）。
    void RegisterDefault(size_t worker_index, NatsHandler handler);

    /// 取该槽位的分发入口；该槽位无任何登记时返回空。
    HandlerPtr Entry(size_t worker_index) const;

    /// 已登记入口的槽位数（ActivateSharded 日志用）。
    size_t EntryCount() const;

    /// 某槽位登记的编号数（诊断 / 单测）。
    size_t TypeCount(size_t worker_index) const;

    void Clear();

    /// 按 (槽位, meta.type) 二次分发。返回是否找到并调用了回调。
    /// 仅供分发入口与单测调用；执行回调时不持表锁。
    /// MsgMode::Response 一律不进表（回复走 inbox）。
    bool Dispatch(size_t worker_index, const Meta& meta,
                  const std::vector<uint8_t>& body, const std::string& reply_to) const;

private:
    struct Slot
    {
        std::unordered_map<uint32_t, HandlerPtr> by_type;
        HandlerPtr default_handler;
        HandlerPtr entry;
    };

    mutable std::mutex                      mutex_;
    std::array<Slot, NatsMaxWorkerSlots>    slots_{};
};

/// 分片目标 Worker 解析器的注入签名（由 assembly 适配 Router::ResolveWorkerIndex）。
using NatsWorkerIndexResolver = std::function<size_t(uint32_t, uint64_t)>;

/// 分片订阅消息的目标 Worker 解析：
///   normal_worker_count == 0（单测 / 无 Normal Worker 进程）→ 固定主线程槽位 0；
///   其余情况调用注入的 resolver（Router::ResolveWorkerIndex），
///   kNatsInvalidWorkerIndex 表示路由判定丢弃（如 Stateful 未绑定实体）。
size_t ResolveShardWorkerIndex(const NatsWorkerIndexResolver& resolver,
                               uint32_t message_type,
                               uint64_t user_unique_id, size_t normal_worker_count);

/// 老消息身份补全：Meta 里已带 player_id 时原样返回；为 0 且登记了 key_of 时
/// 从 body 提取。key_of 抛异常 / 返回 0 时返回 0（由 Router 按系统消息落主线程）。
/// 只补身份，不参与选线程决策。
uint64_t CompleteShardPlayerId(const Meta& meta, const std::vector<uint8_t>& body,
                               const NatsShardKeyFn& key_of);

}
} // export
