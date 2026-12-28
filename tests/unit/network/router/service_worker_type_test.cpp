// ============================================================================
// tests/unit/network/router/service_worker_type_test.cpp — 枚举与消息编号分段契约
// ============================================================================
#include "common/test_common.h"

#include "network/router/service_worker_type.h"
#include "network/router/message_type.h"

#include <cstdint>

TEST_CASE("router enums: ServiceWorkerType 连续且为 uint8_t", "[unit][router][enum]")
{
    static_assert(std::is_same_v<std::underlying_type_t<gb::ServiceWorkerType>, uint8_t>);
    REQUIRE(gb::SWT_Normal == 0);
    REQUIRE(gb::SWT_AI == 1);
    REQUIRE(gb::SWT_Navigation == 2);
    REQUIRE(gb::SWT_Count == 3);
}

TEST_CASE("router enums: MessageType 段位起点与 stride 一致", "[unit][router][enum]")
{
    static_assert(std::is_same_v<std::underlying_type_t<gb::MessageType>, uint32_t>);
    REQUIRE(gb::MT_Begin == 0);
    REQUIRE(gb::MT_EchoBench / 10000 == 0); // 段位 0，进程内
    REQUIRE(gb::MT_Http % 10000 == 0);
    REQUIRE(gb::MT_Segment_Game_Begin == 40000);
    REQUIRE(gb::MT_Segment_Scene_Begin == 50000);
    REQUIRE(gb::MT_Segment_Mail_Begin == 60000);
    REQUIRE(gb::MT_Segment_Chat_Begin == 70000);
    REQUIRE(gb::MT_Game_ClientMsg == 40001);
    REQUIRE(gb::MT_Scene_ClientMsg == 50001);
    REQUIRE(gb::MT_Mail_Send == 60001);
    REQUIRE(gb::MT_Chat_Message == 70001);
    REQUIRE(gb::MT_End > gb::MT_Chat_Message);
    for (uint32_t t : {gb::MT_Heartbeat_Ping, gb::MT_Heartbeat_Pong,
                       gb::MT_Auth_Register, gb::MT_Auth_Login,
                       gb::MT_Player_Load, gb::MT_Route_Pick,
                       gb::MT_Game_PlayerOffline, gb::MT_Scene_PlayerOffline})
        REQUIRE(t < 10000); // 进程内段不参与 gate 转发
}
