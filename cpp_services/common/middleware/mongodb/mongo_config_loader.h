#pragma once
// ============================================================================
// common/middleware/mongodb/mongo_config_loader.h — config.yml mongodb: 段加载
//
// 与 redis_config_loader 对称：只读 ConfigLoader，不触碰网络；
// 口令支持 .env / ${VAR} / file:PATH（经 ResolveSecret）。
// ============================================================================
#include "middleware/mongodb/mongo_config.h"

#include <string>

namespace gb
{

/// 从 config.yml 的 mongodb: 段加载并校验配置；失败返回 false 并填 err。
/// 配置缺失时不报错以外的副作用——是否需要启用以调用方是否调用为准。
bool LoadMongoConfig(MongoConfig& cfg, std::string& err);

} // namespace gb
