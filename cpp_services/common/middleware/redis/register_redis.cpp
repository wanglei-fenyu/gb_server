#include "gb_base_prelude.h"
import gb.base.log;

// Redis Lua API 注册入口：按命令组调用各注册函数。
#include "register_redis_internal.h"

// ═════════════════════════════════════════════════════════════════════════════
// 注册函数
// ═════════════════════════════════════════════════════════════════════════════

void register_redis(std::shared_ptr<Script>& scriptPtr)
{
    auto redis = scriptPtr->create_table("redis");

    RegisterRedisConnection(redis);
    RegisterRedisKv(redis);
    RegisterRedisHash(redis);
    RegisterRedisList(redis);
    RegisterRedisZSet(redis);
    RegisterRedisKey(redis);
    RegisterRedisGeneric(redis);
    RegisterRedisAwait(redis);

    gb::log::Info(std::source_location::current(), "Redis Lua API registered (async + await)");
}
