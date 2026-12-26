#pragma once
// ============================================================================
// server/gateway_server/gateway_route.h — gate 转发决策（纯逻辑，无 IO）
//
// 三层判定，顺序固定（对应整体方案）：
//   ① 黑名单：命中直接丢（优先级最高，protected 由 MessageCatalog 保证拉黑不了）
//   ② 段位查表：segment = type / message_stride；查 config.yml 的 message_routes
//   ③ 会话绑定 / 同组校验：TCP 专线段必须先绑定玩家，且只能走同组 game
//
// 决策结果只是一个结构体，怎么发（TCP 专线 / NATS / 本地回包）由适配层决定，
// 因此这里可以完整单测所有分支，不需要网络。
// ============================================================================
#include "network/router/message_catalog.h"
#include "misc/runtime_config.h"

#include <cstdint>
#include <map>
#include <memory>
#include <string>

namespace gb::gateway
{

enum class ForwardKind
{
    Drop,     ///< 拒绝（黑名单 / 未登记 / 未绑定 / 配置错误）
    Local,    ///< 进程内段（0..3），gate 自己处理，例如心跳
    TcpGame,  ///< 同组 game 的 TCP 专线
    TcpScene, ///< 同组 scene 的 TCP 专线
    Nats,     ///< Go 服务的 NATS 旁路
};

const char* ForwardKindName(ForwardKind kind);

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
    /// catalog 为 message_ids.yml 视图（已 ApplyBlacklist）；routes 来自 config.yml。
    ForwardRouter(std::shared_ptr<gb::net::MessageCatalog> catalog,
                  std::map<int, gb::config::RouteRule> routes);

    /// @param bound 客户端会话是否已绑定玩家（花名册校验通过）
    ForwardDecision Decide(uint32_t type, bool bound) const;

    static bool IsInternalSegment(int segment) { return segment >= 0 && segment < 4; }

private:
    std::shared_ptr<gb::net::MessageCatalog> catalog_;
    std::map<int, gb::config::RouteRule>     routes_;
};

} // namespace gb::gateway
