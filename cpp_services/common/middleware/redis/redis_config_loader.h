#pragma once
// ============================================================================
// common/middleware/redis/redis_config_loader.h — config.yml redis: 段加载
//
// 谁需要连 Redis 谁调用（db 的会话/花名册池、game 的片归属目录池），
// 避免每个服务各写一份解析规则。只读 ConfigLoader，不触碰网络。
// ============================================================================
#include "middleware/redis/redis_config.h"

#include <string>

namespace gb
{

/// 从 config.yml 的 redis: 段加载并校验配置；失败返回 false 并填 err。
bool LoadRedisConfig(RedisConfig& cfg, std::string& err);

} // namespace gb
