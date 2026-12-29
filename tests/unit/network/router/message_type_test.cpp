#include "gb_base_prelude.h"
import gb.contracts;

// ============================================================================
// tests/unit/network/router/message_type_test.cpp — 消息号枚举常量
// ============================================================================
#include "common/test_common.h"


TEST_CASE("router enums: 进场景协议编号落在 game 段", "[unit][router][enum]")
{
    REQUIRE(gb::MT_Game_EnterScene == 40003);
    REQUIRE(gb::MT_Game_EnterSceneResp == 40004);
    REQUIRE(gb::MT_Game_EnterScene / 10000 == 4);
    REQUIRE(gb::MT_Game_EnterSceneResp / 10000 == 4);
    REQUIRE(gb::MT_Game_PlayerDataGet == 40005);
    REQUIRE(gb::MT_Game_PlayerDataGetResp == 40006);
    REQUIRE(gb::MT_Game_PlayerDataSet == 40007);
    REQUIRE(gb::MT_Game_PlayerDataSetResp == 40008);
}
