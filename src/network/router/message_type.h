#pragma once
#include <cstdint>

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

	// AI模块
    MT_AI_Run				 = 10000,
    MT_AI_Skill				 = 10001,

	// 寻路模块
	MT_AStar				= 20000,
	MT_LineFindPath			= 20001,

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

	// 跨进程段位起点（stride=10000；0..3 保留给进程内，gate 不转发）
	MT_Segment_Game_Begin	= 40000,
	MT_Segment_Scene_Begin	= 50000,
	MT_Segment_Mail_Begin	= 60000,
	MT_Segment_Chat_Begin	= 70000,

	// 具体跨进程协议（type = segment * stride + index）
	MT_Game_ClientMsg		= 40001,
	MT_Game_ClientEcho		= 40002,
	MT_Scene_ClientMsg		= 50001,
	MT_Scene_Reply			= 50002,
	MT_Mail_Send			= 60001,
	MT_Chat_Message			= 70001,

	MT_End,

};

}