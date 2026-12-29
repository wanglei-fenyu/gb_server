// ============================================================================
// gb.contracts — 头文件合并模块（S7）
// 源：contracts/message_type.h, contracts/app_types.h, contracts/message_catalog.h, contracts/nats_subject.h, contracts/runtime_config.h
// ============================================================================
module;
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <set>
#include <vector>

export module gb.contracts;
export import gb.base.config;
export import gb.base.misc;
export {
/*
	本文件只定义消息类型
*/
namespace gb
{
enum MessageType : uint32_t
{
    MT_Begin = 0, // 消息开始

	// 普通消息
    MT_Login				 = 0,
    MT_EnterScene			 = 1,
    MT_EchoBench			 = 2, // 全链路 echo 压测（%10000 → Normal worker）

	// HTTP 模块（Lua 路由，30000 % 10000 = 0 → Normal worker）
	MT_Http					= 30000,

	// 段 0：进程内 / 服务间管理协议（gate 不转发；编号以 message_ids.yml 为准）
	MT_Heartbeat_Ping		= 10,
	MT_Heartbeat_Pong		= 11,
	MT_Auth_Register		= 20,
	MT_Auth_Login			= 21,
	MT_Player_Load			= 22,
	MT_Route_Pick			= 23,
	MT_Route_Get			= 24,
	MT_Route_Set			= 25,
	MT_Route_Del			= 26,
	MT_Player_Login			= 27,
	MT_Internal_Probe		= 28,
	MT_Game_PlayerOffline	= 29, // gate -> 同组 game（TCP 专线）
	MT_Scene_PlayerOffline	= 30, // gate -> 同组 scene（NATS 组广播）
	MT_Scene_Switch			= 31, // 跨实例切图（NATS 定向 scene.switch.<id>，见 nats_subject.h）
	MT_Slice_Resolve		= 32, // game -> db：解析/首次登记片归属（<cluster>:slices，无 pub/sub）
	MT_Scene_Presence_Get	= 33, // 查玩家当前场景位置（<cluster>:player_scene:<player_id>）
	MT_Scene_Presence_Bind	= 34, // scene -> db：进入/切图后覆盖写玩家场景位置
	MT_Scene_Presence_Unbind = 35, // scene -> db：离开/离线按 scene_instance+slice_id 条件删

	// 跨进程段位起点（stride=10000；0..3 保留给进程内，gate 不转发）
	MT_Segment_Game_Begin	= 40000,
	MT_Segment_Scene_Begin	= 50000,
	MT_Segment_Mail_Begin	= 60000,
	MT_Segment_Chat_Begin	= 70000,

	// 具体跨进程协议（type = segment * stride + index）
	MT_Game_ClientMsg		= 40001,
	MT_Game_ClientEcho		= 40002,
	MT_Game_EnterScene		= 40003, // 客户端请求进入场景片（gate -> game）
	MT_Game_EnterSceneResp	= 40004, // game 回包：scene KCP 直连地址
	MT_Game_PlayerDataGet	= 40005, // 客户端查玩家业务数据（gate -> game）
	MT_Game_PlayerDataGetResp = 40006, // game 回包：玩家 MongoDB 数据
	MT_Game_PlayerDataSet	= 40007, // 客户端写玩家业务数据（gate -> game）
	MT_Game_PlayerDataSetResp = 40008, // game 回包：写入后的数据
	MT_Scene_ClientMsg		= 50001,
	MT_Scene_Reply			= 50002,
	MT_Mail_Send			= 60001,
	MT_Chat_Message			= 70001,

	MT_End,

};

}

// 连续枚举：数值即端口分块槽位，port = port_bases[kind] + app_type * port_stride + (instance_id - 1)
enum APP_TYPE
{
    APP_None = 0,
    APP_DB = 1,
    APP_GAME = 2,
    APP_SCENE = 3,
    APP_GATEWAY = 4,
    APP_LOGIN = 5,
    APP_MAIL = 6,
    APP_CHAT = 7,
    APP_MAX = APP_CHAT,
};


class AppTypeMgr : public Singleton<AppTypeMgr>
{
public:
    AppTypeMgr();
	std::string GetAppName(APP_TYPE appType);
    std::pair<std::string, std::string> GetServerIpPort(
        APP_TYPE app_type = APP_None,
        gb::config::EndpointKind kind = gb::config::EndpointKind::Tcp);

    /// 按 (app_type, kind, 当前实例号) 从 config.yml 端口表取 endpoint。
    /// 失败返回 false 并把原因写入 err（含 yml 路径 / 端点信息）。
    bool TryGetServerIpPort(APP_TYPE app_type,
                            gb::config::EndpointKind kind,
                            std::pair<std::string, std::string>& out,
                            std::string& err);

	/// 当前进程的 APP_TYPE 是否为已登记类型（1..APP_MAX）。
	static bool IsValidAppType(int value);

private:
	std::map<APP_TYPE, std::string> _names;
};

// ============================================================================
// contracts/message_catalog.h — 消息编号清单（唯一事实来源的 C++ 视图）
//
// 与 resource/config/message_ids.yml、Go 侧 internal/common/msgids 语义一致：
//   type = segment * message_stride + index
// 职责单一：加载 + 校验 + 查询编号、段位、黑名单、protected、段位路由；不碰网络、不碰业务。
// 清单本身就是唯一事实源：每条消息的 transport / app / subject / group_scoped 即路由规则，
// 不再由 config.yml 的 message_routes 重复登记。ValidateRoutes 只做清单自校验，
// 需要核对服务名时由调用方传入 service_types 的名称集合，本模块不依赖 ConfigLoader。
// ============================================================================

namespace gb::net
{

struct MessageEntry
{
    uint32_t    type{0};
    int         segment{0};
    int         index{0};
    std::string name;
    std::string proto;
    std::string transport; ///< internal / tcp / nats / direct
    std::string app;       ///< 目标服务名（internal 时为空）
    std::string subject;   ///< NATS 订阅名（transport=nats 时有效）
    bool        group_scoped{false};
    bool        deprecated{false};
};

class MessageCatalog
{
public:
    /// 从 message_ids.yml 加载并做自校验（编号唯一、index < stride、protected 存在）。
    /// 失败返回 false，err 含具体条目名与原因。可重复调用（先 Clear）。
    bool Load(const std::string& path, std::string& err);
    void Clear();

    int  Stride() const { return stride_; }

    const std::vector<MessageEntry>& Entries() const { return entries_; }
    const MessageEntry* Find(uint32_t type) const;
    const MessageEntry* FindByName(const std::string& name) const;

    /// type 所属段位；stride 未加载时返回 -1。
    int SegmentOf(uint32_t type) const;

    /// 清单自校验（替代原来「清单 vs message_routes 两边比对」）：
    ///   ① segment >= internal_segment_max 的跨进程条目（跳过 deprecated 墓碑）
    ///      transport 必须为 tcp/nats/direct、app 非空、nats 必须有 subject；
    ///      direct 表示客户端直连目标服务（gate 不转发），subject 必须为空；
    ///   ② 同一段位内所有条目的 transport/app/subject/group_scoped 必须一致
    ///      （段位级路由规则才能唯一，网关按 type 查表才不会自相矛盾）；
    ///   ③ known_apps 非空时，app 必须在 config.yml 的 service_types 登记。
    /// internal_segment_max 为「进程内段位上界」（不含），默认 4（0..3）。
    bool ValidateRoutes(const std::set<std::string>& known_apps,
                        std::string& err, int internal_segment_max = 4) const;

    /// 应用黑名单（单编号 / 整段）。命中 protected 编号或其所在段直接失败。
    bool ApplyBlacklist(const std::set<uint32_t>& types,
                        const std::set<int>& segments, std::string& err);

    bool IsBlacklisted(uint32_t type) const;
    bool IsProtected(uint32_t type) const;
    const std::set<int>& BlacklistedSegments() const { return blacklist_segments_; }

private:
    int                    stride_{0};
    std::vector<MessageEntry> entries_;
    std::map<uint32_t, std::size_t> by_type_;
    std::map<std::string, std::size_t> by_name_;
    std::set<uint32_t>     protected_;
    std::set<uint32_t>     blacklist_types_;
    std::set<int>          blacklist_segments_;
};

} // namespace gb::net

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
// 队列名逻辑值为 <svc>-svc，wire 值为 <cluster>-<svc>-svc（Go SVC_NATS_QUEUE 默认值与之一致）。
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

// ============================================================================
// contracts/runtime_config.h — 新增配置段的结构化读取（C++ 侧）
//
// 只解析 config.yml 里的纯结构段（service_types / blacklist /
// heartbeat / player_route / worker / thread_pool / virtual_nodes），不做 ${KEY} 展开：这些段不含敏感信息，
// 展开工作由 ConfigLoader 负责其余部分。消息编号与段位路由统一由 message_ids.yml 提供。
// 分组不再写在配置里：game/gateway 实例用启动参数 -g <组号>、-w <权重> 声明身份，
// 当前有哪些组、每组权重由 db 从 etcd 在线实例实时聚合。
// 职责单一：文件 → 结构体 + 校验；不连网络、不碰 etcd / NATS。
// ============================================================================

namespace gb::config
{

struct BlacklistDef
{
    std::set<uint32_t> types;
    std::set<int>      segments;
};

struct HeartbeatDef
{
    int client_interval_sec{10};
    int miss{3};
    int idle_timeout_sec{45};
    int ka_idle_sec{30};
    int ka_interval_sec{10};
    int ka_count{3};
};

struct PlayerRouteDef
{
    int         ttl_sec{604800}; // 兜底 TTL（7 天）；下线时 gateway 发 MT_Route_Del 主动删除
    std::string pick_strategy{"consistent_hash"};
    int         load_report_interval_sec{5};
    int         capacity_per_game{1000};
};

struct RuntimeConfig
{
    // message_stride / 段位路由由 message_ids.yml 唯一提供（MessageCatalog），
    // 这里不再重复配置，避免两份事实漂移。
    // virtual_nodes 是一致性 hash 的静态精度系数，只在 config.yml 配一份（db 的 PlayerPicker 用）。
    int                   virtual_nodes{64};
    /// service_types 的 name → app_type 反查表（网关把清单里的 app 名换成 APP_TYPE 数字）。
    std::map<std::string, int> app_type_by_name;
    BlacklistDef          blacklist;
    HeartbeatDef          heartbeat;
    PlayerRouteDef        player_route;
    /// 每类服务的 Normal Worker 数量（config.yml 的 worker: 段，键为服务名，缺省 1）。
    std::map<std::string, int> workers;
    /// 各服务的抢占式线程池线程数（config.yml 的 thread_pool: 段，键为服务名，
    /// 值 0..64；未列出的服务不启动线程池）。
    std::map<std::string, int> thread_pool_sizes;

    /// 服务名反查 APP_TYPE；未登记返回 0。
    int AppTypeOf(const std::string& service) const;
    /// 已登记的服务名集合（供 MessageCatalog::ValidateRoutes 核对 app 字段）。
    std::set<std::string> ServiceNames() const;
    /// 某类服务配置的 Worker 数；未配置返回 1。
    int WorkerCountOf(const std::string& service) const;
    /// 某类服务配置的抢占式线程池线程数；未配置或 0 返回 0（不启动）。
    int ThreadPoolSizeOf(const std::string& service) const;
    /// 构造某组某实例 game 的专属 NATS 通道前缀。
    static std::string GameSubject(int group, int instance);
};

/// 从 config.yml 加载上述结构段并校验；失败返回 false，err 含具体路径与原因。
bool LoadRuntimeConfig(const std::string& yml_path, RuntimeConfig& out, std::string& err);

} // namespace gb::config
} // export
