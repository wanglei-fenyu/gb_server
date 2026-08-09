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

	MT_End,

};

}