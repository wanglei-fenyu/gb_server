// ============================================================================
// tests/unit/network/router/message_type_test.cpp — 消息号枚举常量
// ============================================================================
#include "common/test_common.h"

#include "network/router/message_type.h"

TEST_CASE("router enums: 进场景协议编号落在 game 段", "[unit][router][enum]")
{
    REQUIRE(gb::MT_Game_EnterScene == 40003);
    REQUIRE(gb::MT_Game_EnterSceneResp == 40004);
    REQUIRE(gb::MT_Game_EnterScene / 10000 == 4);
    REQUIRE(gb::MT_Game_EnterSceneResp / 10000 == 4);
}
