// ============================================================================
// gb.server.gateway.core : forward — ForwardKind/ForwardDecision/ForwardRouter
// ============================================================================
module;
#include <cstdint>
#include <map>
#include <string>
#include <memory>
#include <vector>

export module gb.server.gateway.core : forward;
import gb.contracts;
import gb.base.buffer;
import gb.net.io;
import :game_link;
export {
// ============================================================================
// server/gateway/core/forward/forward.cppm — gate 转发决策（纯逻辑，无 IO）
//
// 三层判定，顺序固定（对应整体方案）：
//   ① 黑名单：命中直接丢（优先级最高，protected 由 MessageCatalog 保证拉黑不了）
//   ② 按编号查清单：MessageCatalog::Find(type) 得到 transport/app/subject/group_scoped
//      （message_ids.yml 是唯一事实源，不再有 config.yml 的 message_routes 第二份表）
//   ③ 会话绑定 / 同组校验：TCP 专线段必须先绑定玩家，且只能走同组 game
//
// 决策结果只是一个结构体，怎么发（TCP 专线 / NATS / 本地回包）由适配层决定，
// 因此这里可以完整单测所有分支，不需要网络。
// ============================================================================


namespace gb::gateway
{

enum class ForwardKind
{
    Drop,     ///< 拒绝（黑名单 / 未登记 / 未绑定 / 配置错误）
    Local,    ///< 进程内段（0..3），gate 自己处理，例如心跳
    TcpGame,  ///< 同组 game 的 TCP 专线（gate 唯一的 TCP 出向链路）
    Nats,     ///< Go 服务的 NATS 旁路
};

const char* ForwardKindName(ForwardKind kind);

/// 纯中转取 body：ReadBuffer 读游标已越过 Meta（ReadMeta 已消费），按帧声明的
/// data_size 拷出剩余字节；声明长度与缓冲区实际剩余不符、越界或读取不足时返回 false，
/// 且不向调用方交付半截数据。成功时只做一次 body 拷贝，后续由发送/发布层拼帧。
bool CopyRelayPayload(const gb::ReadBufferPtr& buffer, int64_t data_size, std::string& out);

struct ForwardDecision
{
    ForwardKind kind{ForwardKind::Drop};
    std::string reason;        ///< 决策说明（日志 / 指标标签）
    int         segment{0};
    int         app_type{0};
    std::string subject;       ///< Nats 时的目标 subject
    bool        group_scoped{false};

    bool Accepted() const { return kind != ForwardKind::Drop; }
};

class ForwardRouter
{
public:
    /// catalog 为 message_ids.yml 视图（已 ApplyBlacklist），同时是段位路由的唯一事实源；
    /// app_type_by_name 来自 config.yml 的 service_types，把清单里的 app 名换成 APP_TYPE 数字。
    ForwardRouter(std::shared_ptr<gb::net::MessageCatalog> catalog,
                  std::map<std::string, int> app_type_by_name);

    /// @param bound 客户端会话是否已绑定玩家（花名册校验通过）
    ForwardDecision Decide(uint32_t type, bool bound) const;

    static bool IsInternalSegment(int segment) { return segment >= 0 && segment < 4; }

private:
    int AppTypeOf(const std::string& name) const;

    std::shared_ptr<gb::net::MessageCatalog> catalog_;
    std::map<std::string, int>               app_type_by_name_;
};

/// route.del 的 db 发布目标：网关只对玩家离线路由删除做定向，按 player_id 选 owner。
struct DbRouteDelTarget
{
    /// 逻辑 NATS subject（不含 cluster 前缀，NatsManager::Publish 统一加 <cluster>.）：
    /// 有在线 db 时为 db.req.<owner>，否则回退任意层 db.req。
    std::string subject;
    /// 选中的 owner 实例号；0 表示没有可用 db 目录，已回退 db.req。
    int owner_instance{0};
};

/// 选择 route.del 的发布目标：db_instance_ids 为在线 db 实例号快照（可含重复/非法值，
/// 非法值由 gb::contracts::RankDbOwners 过滤）；空列表表示目录未就绪或没有在线 db。
DbRouteDelTarget SelectDbRouteDelTarget(uint64_t player_id, const std::vector<int>& db_instance_ids);

} // namespace gb::gateway
} // export
