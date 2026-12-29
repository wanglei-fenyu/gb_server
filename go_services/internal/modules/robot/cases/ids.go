// Package cases 是机器人测试步骤的实现集合。
//
// 新增步骤：在本目录新建一个文件，实现 robot.Case 并在 init() 中调用
// robot.Register；编号在下方登记，只增不复用，废弃用例保留编号并标 deprecated。
// 调度器、配置解析、报告均无需改动。
package cases

// 用例编号清单（只增不复用，与 resource/config/message_ids.yml 同一规矩）。
const (
	IDRegister      = 1  // 注册账号（POST /api/register）
	IDLogin         = 2  // 登录并拿到 player_id / token / gateway
	IDConnectGate   = 3  // TCP 连接 gate
	IDHeartbeat     = 4  // 协议层 ping / pong
	IDClientEcho    = 5  // ClientMessage → EchoMessage
	IDDisconnect    = 6  // 主动断连（触发离线通知）
	IDEnterScene    = 7  // 经 gate 向 game 请求进入场景片，拿 scene KCP 地址
	IDConnectScene  = 8  // 用下发的 kcp_addr 直连 scene（不经 gate）
	IDSceneEnter    = 9  // 直连首包携带片 ID 进入，校验实体路由绑定后的 ack
	IDSceneAction   = 10 // 片内动作广播
	IDSceneLeave    = 11 // 离开片并关闭 KCP 直连
	IDPlayerDataGet = 12 // 查询玩家业务数据（MongoDB player_data）
	IDPlayerDataSet = 13 // 设置玩家业务数据（MongoDB upsert，没有则创建）
)
