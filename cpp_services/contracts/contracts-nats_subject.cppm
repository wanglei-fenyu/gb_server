// ============================================================================
// gb.contracts : nats_subject — NATS subject 命名规范（纯逻辑）
// ============================================================================
module;
#include <string>

export module gb.contracts : nats_subject;
import gb.base.config;
import gb.base.misc;
export {
// ============================================================================
// contracts/nats_subject.h — NATS subject 命名规范（纯逻辑，无 IO）
//
// 投递语义由订阅方式决定，subject 只表达"消息给谁"。构造器输出逻辑 subject
// （不含集群前缀、也不以 gb. 开头），由 NATS 客户端层（NatsManager / Go natsclient）
// 统一前置 `<cluster>.` 后发到线上（wire 形态）：
//   固定实例   <cluster>.<svc>.<group>.<instance>.<action>   例 win_dev.game.1.3.player.login
//   任意实例   <cluster>.<svc>.<action>                      例 win_dev.db.req
//   定向实例   <cluster>.<svc>.<action>.<instance>           例 win_dev.db.req.2
//   全体广播   <cluster>.<svc>.broadcast.<topic>             例 win_dev.game.broadcast.reload
//   组内广播   <cluster>.<svc>.<group>.broadcast.<topic>     例 win_dev.game.1.broadcast.evt
//   组全服务   <cluster>.group.<group>.broadcast.<topic>     例 win_dev.group.1.broadcast.evt
// 构造器返回值即逻辑名（例 game.1.3.player.login / db.req / group.1.broadcast.evt）。
//
// 「定向实例」在现有动作主题后追加一段实例号（1..100），与「任意实例」互不重叠：
// 任意层 <svc>.<action> 仍由队列组 <cluster>-<svc>-svc 负载均衡，定向层由各实例
// 订阅自己的 <svc>.*.<id>，不带队列组。不能用一条 <svc>.<action>.* 的
// 队列订阅同时承担两种语义，否则定向消息会被队列组随机分走，或出现
// 「队列组 + 专属订阅各收一份」的重复处理。
// 队列名逻辑值为 <svc>-svc（Go SVC_NATS_QUEUE 默认值同），wire 值为 <cluster>-<svc>-svc。
// 保留词 broadcast / group / all 不得出现在服务名或动作/主题的任意一段；
// 动作/主题任一段都不允许是纯数字，以免与组号、实例号段位混淆。
// 发布端永远发具体 subject；通配符 * / > 仅允许出现在订阅端：
// * 匹配一段，> 匹配剩余一段或多段（必须是最后一段，故 > 不能用于「动作不定长 + 末尾实例号」），
// 由 ActionSubscribe / AllSubscribe 生成，其余构造器不接受含通配符的 subject。
// 定向订阅直接用 Instance 生成的精确 subject 且不带队列组。
// 所有 subject 必须经本构造器生成（或由 message_ids.yml 声明并受 Parse 校验）；
// 业务代码里写逻辑名，不再手写 gb. 前缀或集群名；Parse 接收 wire 形态并校验首段集群名。
// 同段位的多种消息编号共用一个 subject（如 db 的 7 个编号共用 db.req），
// 由 meta.type 在目标 Worker 内二次分发，不按消息编号拆主题。
// ============================================================================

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
/// 定向到某个进程实例（不分组的服务也适用），逻辑名：<svc>.<action>.<instance>。
/// instance 1..100；发布用，定向订阅也用这个精确 subject 且不带队列组。
std::string Instance(const std::string& service, const std::string& action, int instance);
/// 某动作定向层的旁听订阅 subject（含通配符，仅订阅端可用），逻辑名：<svc>.<action>.*
/// * 匹配末尾一段实例号；不带队列组时每个订阅者各收一份，用于监控/审计。
std::string ActionSubscribe(const std::string& service, const std::string& action);
/// 全类服务旁听订阅 subject（含通配符，仅订阅端可用），逻辑名：<svc>.>
/// 不带队列组时每个订阅者各收一份，用于监控/审计旁路，不参与业务处理。
std::string AllSubscribe(const std::string& service);
std::string Broadcast(const std::string& service, const std::string& topic);
std::string GroupBroadcast(const std::string& service, int group, const std::string& topic);
std::string GroupAllBroadcast(int group, const std::string& topic);
std::string QueueName(const std::string& service);

/// 玩家离线通知（gate -> 同组 scene 实例），逻辑名：scene.<group>.broadcast.player.offline
/// 网关不维护玩家的场景归属，发组内广播；同组各 scene 实例只清理实际托管该玩家的分片。
std::string ScenePlayerOfflineSubject(int group);
/// scene 侧订阅 subject：scene 不参与分组（启动不写组号，group <= 0），没有组号时
/// 退化为通配订阅 scene.*.broadcast.player.offline，收到后只按本地状态清理。
std::string ScenePlayerOfflineSubscribeSubject(int group);

/// 解析 wire 形态 subject（<cluster>.<svc>...；历史 gb.* 与非法串返回 Unknown）。
ParsedSubject Parse(const std::string& subject);

} // namespace gb::nats
} // export
