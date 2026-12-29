module;

#include <source_location>
#include <memory>
#include <asio.hpp>
#include <asio/error.hpp>
#include <string>
#include <optional>
#include <bsoncxx/array/view.hpp>
#include <bsoncxx/document/view.hpp>
#include <bsoncxx/types/bson_value/view.hpp>
#include <mutex>
#include <thread>
#include <bsoncxx/array/value.hpp>
#include <bsoncxx/document/value.hpp>
#include <sol/sol.hpp>
module gb.assembly.middleware;
import gb.base.define;
import gb.base.log;
import gb.middleware.redis;
import gb.net.io;
import gb.runtime.worker;
import gb.script.core;
// Redis Lua API 注册入口：按命令组调用各注册函数。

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
