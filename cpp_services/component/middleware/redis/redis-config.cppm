// ============================================================================
// gb.middleware.redis : config — RedisConfig 与 config.yml redis: 段加载
// ============================================================================
module;
#include <cstdint>
#include <string>

export module gb.middleware.redis : config;
import gb.base.define;
import gb.base.log;
import gb.net.base;
export {
struct RedisConfig {
    std::string host         = "127.0.0.1";
    uint16_t    port         = 6379;
    std::string password;
    int         db_index     = 0;      ///< 选库编号，-1 表示不执行 SELECT
    int         pool_size    = 4;      ///< 连接池大小
    int         timeout_ms   = 5000;   ///< 读写超时（毫秒）
};

// ============================================================================
// cpp_services/component/middleware/redis/redis-config.cppm — config.yml redis: 段加载
//
// 所有 C++ 服务统一由 gb::RedisRuntime 在启动时调用（assembly::OnServicesReady），
// 也可供需要独立 Redis 池的工具/单测调用；避免每个服务各写一份解析规则。只读 ConfigLoader，不触碰网络。
// ============================================================================


namespace gb
{

/// 从 config.yml 的 redis: 段加载并校验配置；失败返回 false 并填 err。
bool LoadRedisConfig(RedisConfig& cfg, std::string& err);

} // namespace gb
} // export
