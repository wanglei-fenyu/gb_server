// ============================================================================
// gb.server.scene.core : slice_worker — SliceWorkerTable 片归属 Worker 映射
// ============================================================================
module;
#include <cstdint>
#include <unordered_map>
#include <cstddef>
#include <mutex>

export module gb.server.scene.core : slice_worker;
import gb.net.io;
import gb.runtime.worker;
import :scene;
export {
// ============================================================================
// server/scene/core/slice_worker/scene_core-slice_worker.cppm — 场景片 ID → Worker 的全局映射表
//
// scene 进程专属业务状态：只编进 scene_server（tests 显式链接做单测），
// 不属于 common 的公共通用层 / 中间件接入层。
//
// 两层归属，职责严格分开（与 worker/sharding.h 的「线程槽位 shard」也区分）：
//   ① 实例层（跨进程全局）：Redis hash <cluster>:slices 的 field slice_id → scene 实例 + KCP 地址，
//      由 game 查表后把直连地址下发给客户端（见 middleware/redis/slice_directory.h、
//      db 的 scene_store（Redis hash <cluster>:slices）；片到 scene 实例的归属也存在那里。
//   ② Worker 层（scene 进程内全局）：slice_id → worker_index，就是本表。
//      客户端直连到某台 scene 后，进程内所有逻辑 Worker 共享这张表，
//      决定该片托管在哪个 Worker 上，供实体路由使用。
//
// 生命周期与「搬家」流程：
//   - 客户端直连后第一次进入场景片会携带 slice_id；AllowUnboundTypes 让首包
//     hash 兜底落到任意 Worker，处理器 Resolve(slice_id) 查表（未登记则由
//     Pick 的选址策略确定性登记，并发登记结果一致）。
//   - 目标 Worker 把玩家加入片内状态（搬家），绑定生效后由 Router 的
//     SubmitBindSingle(player_id, worker) 注册玩家实体路由表（player_id → worker）。
//   - 之后该玩家所有消息由 Router(Stateful) 查实体路由表直达片的 Owner Worker。
//   - 玩家离线：SubmitUnbind(player_id) 删除实体路由表项；本表不清玩家绑定，
//     片归属默认保留，避免后续玩家进同一片时片在 Worker 间漂移。
//     要迁移扩容须显式 Rebind / Release。
//
// 纯逻辑 + 互斥保护，不碰网络 / etcd / Router，可独立单测。
// ============================================================================

namespace gb
{

class SliceWorkerTable
{
public:
    /// scene 进程级单例：所有逻辑 Worker 看到同一份片归属。
    static SliceWorkerTable& Instance();

    /// 用当前进程的 Normal Worker 数初始化（SceneApp::OnServerInit 调一次）。
    /// 重复调用会清空已有映射，按新拓扑重新登记。
    void   Init(size_t worker_count);
    size_t WorkerCount() const;

    /// 查/登记片归属，返回 Worker 下标 1..N；worker_count == 0 返回 0（主线程），
    /// slice_id == 0（无效片）返回 0。已登记则直接返回表里的值，不重新取模。
    uint32_t Resolve(uint64_t slice_id);

    /// 只查不登记；0 表示未登记或无效。
    uint32_t Lookup(uint64_t slice_id) const;

    /// 显式改绑（片迁移 / 负载再平衡）；worker_index 必须在 1..worker_count 内。
    bool Rebind(uint64_t slice_id, uint32_t worker_index);

    /// 显式释放片归属（片彻底销毁时用）；返回是否确有登记。
    bool Release(uint64_t slice_id);

    size_t Size() const;
    void   Clear();

private:
    /// 全进程唯一的片选址入口（当前为确定性取模，与 ShardWorkerIndex 一致）。
    /// 替换选址策略（如按负载选最闲 Worker）只改这里；SceneShard 不含选址公式，
    /// 运行期一律以本表查出的 worker_index 为准，避免两处口径分叉。
    static uint32_t Pick(uint64_t slice_id, size_t worker_count);

    mutable std::mutex                        mutex_;
    std::unordered_map<uint64_t, uint32_t>    routes_;
    size_t                                    worker_count_{0};
};

} // namespace gb
} // export
