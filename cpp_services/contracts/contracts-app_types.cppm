// ============================================================================
// gb.contracts : app_types — 消息类型枚举、APP_TYPE 与 AppTypeMgr
// ============================================================================
module;
#include <cstdint>
#include <map>
#include <string>
#include <utility>

export module gb.contracts : app_types;
import gb.base.config;
import gb.base.misc;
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
	MT_Session_Verify		= 36, // gate/scene -> db：校验会话 token 归属与有效性
	MT_Session_Activate		= 37, // login -> db：登录整链成功后原子激活会话（写 session + 切换 session_user）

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
} // export
