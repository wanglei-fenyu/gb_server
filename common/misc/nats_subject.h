#pragma once
// ============================================================================
// common/misc/nats_subject.h — NATS subject 命名规范（纯逻辑，无 IO）
//
// 投递语义由订阅方式决定，subject 只表达"消息给谁"：
//   固定实例   gb.<svc>.<group>.<instance>.<action>    例 gb.game.1.3.player.login
//   任意实例   gb.<svc>.<action>                       例 gb.db.mail.send（配合队列 <svc>-svc）
//   全体广播   gb.<svc>.broadcast.<topic>              例 gb.game.broadcast.reload
//   组内广播   gb.<svc>.<group>.broadcast.<topic>      例 gb.game.1.broadcast.evt
//   组全服务   gb.group.<group>.broadcast.<topic>      例 gb.group.1.broadcast.evt
//
// 队列名统一 <svc>-svc（与 Go SVC_NATS_QUEUE 默认值一致）。
// 保留词 broadcast / group / all 不得出现在服务名或动作/主题的任意一段。
// 通配符 * / > 仅允许出现在订阅端，构造器不接受含通配符的 subject。
// 所有 subject 统一以 gb. 开头，必须经本构造器生成（或由 message_ids.yml 声明并
// 受 Parse 校验）；禁止在业务代码里手写无前缀或旧服务名的字符串。
// 同段位的多种消息编号共用一个 subject（如 db 的 7 个编号共用 gb.db.req），
// 由 meta.type 在目标 Worker 内二次分发，不按消息编号拆主题。
// ============================================================================
#include <string>

namespace gb::nats
{

enum class SubjectKind
{
    Unknown,
    Any,
    Fixed,
    Broadcast,
    GroupBroadcast,
    GroupAllBroadcast,
};

struct ParsedSubject
{
    SubjectKind kind{SubjectKind::Unknown};
    std::string service;
    int         group{0};
    int         instance{0};
    std::string action;
};

/// 保留词（不能作为服务名或动作/主题的任一段）。
bool IsReservedToken(const std::string& token);
/// 点分路径（动作/主题）：每段非空、非保留词、无通配符/空白。
bool IsValidTokenPath(const std::string& path);

/// 以下构造器输入非法时返回空串（不做日志、不抛异常）。
std::string InstancePrefix(const std::string& service, int group, int instance);
std::string Fixed(const std::string& service, int group, int instance,
                  const std::string& action);
std::string Any(const std::string& service, const std::string& action);
std::string Broadcast(const std::string& service, const std::string& topic);
std::string GroupBroadcast(const std::string& service, int group, const std::string& topic);
std::string GroupAllBroadcast(int group, const std::string& topic);
std::string QueueName(const std::string& service);

/// 玩家离线通知（gate -> 同组 scene 实例）：gb.scene.<group>.broadcast.player.offline
/// 网关不维护玩家的场景归属，发组内广播；同组各 scene 实例只清理实际托管该玩家的分片。
std::string ScenePlayerOfflineSubject(int group);
/// scene 侧订阅 subject：scene 不参与分组（启动不写组号，group <= 0），没有组号时
/// 退化为通配订阅 gb.scene.*.broadcast.player.offline，收到后只按本地状态清理。
std::string ScenePlayerOfflineSubscribeSubject(int group);

/// 解析新规范 subject（历史 subject 与非法串返回 Unknown）。
ParsedSubject Parse(const std::string& subject);

} // namespace gb::nats
