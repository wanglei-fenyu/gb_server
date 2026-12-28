#pragma once
// ============================================================================
// common/misc/nats_subject.h — NATS subject 命名规范（纯逻辑，无 IO）
//
// 投递语义由订阅方式决定，subject 只表达"消息给谁"：
//   固定实例   gb.<svc>.<group>.<instance>.<action>    例 gb.game.1.3.player.login
//   任意实例   gb.<svc>.<action>                       例 gb.db.req（配合队列 <svc>-svc）
//   定向实例   gb.<svc>.<action>.<instance>            例 gb.db.req.2（不带队列组）
//   全体广播   gb.<svc>.broadcast.<topic>              例 gb.game.broadcast.reload
//   组内广播   gb.<svc>.<group>.broadcast.<topic>      例 gb.game.1.broadcast.evt
//   组全服务   gb.group.<group>.broadcast.<topic>      例 gb.group.1.broadcast.evt
//
// 「定向实例」在现有动作主题后追加一段实例号（1..100），与「任意实例」互不重叠：
// 任意层 gb.<svc>.<action> 仍由队列组 <svc>-svc 负载均衡，定向层由各实例
// 订阅自己的 gb.<svc>.*.<id>，不带队列组。不能用一条 gb.<svc>.<action>.* 的
// 队列订阅同时承担两种语义，否则定向消息会被队列组随机分走，或出现
// 「队列组 + 专属订阅各收一份」的重复处理。
// 队列名统一 <svc>-svc（与 Go SVC_NATS_QUEUE 默认值一致）。
// 保留词 broadcast / group / all 不得出现在服务名或动作/主题的任意一段；
// 动作/主题任一段都不允许是纯数字，以免与组号、实例号段位混淆。
// 发布端永远发具体 subject；通配符 * / > 仅允许出现在订阅端：
// * 匹配一段，> 匹配剩余一段或多段（必须是最后一段，故 > 不能用于「动作不定长 + 末尾实例号」），
// 由 ActionSubscribe / AllSubscribe 生成，其余构造器不接受含通配符的 subject。
// 定向订阅直接用 Instance 生成的精确 subject 且不带队列组。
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
    Instance,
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
/// 定向到某个进程实例（不分组的服务也适用）：gb.<svc>.<action>.<instance>。
/// instance 1..100；发布用，定向订阅也用这个精确 subject 且不带队列组。
std::string Instance(const std::string& service, const std::string& action, int instance);
/// 某动作定向层的旁听订阅 subject（含通配符，仅订阅端可用）：gb.<svc>.<action>.*
/// * 匹配末尾一段实例号；不带队列组时每个订阅者各收一份，用于监控/审计。
std::string ActionSubscribe(const std::string& service, const std::string& action);
/// 全类服务旁听订阅 subject（含通配符，仅订阅端可用）：gb.<svc>.>
/// 不带队列组时每个订阅者各收一份，用于监控/审计旁路，不参与业务处理。
std::string AllSubscribe(const std::string& service);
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
