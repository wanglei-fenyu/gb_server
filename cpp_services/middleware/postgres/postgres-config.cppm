// ============================================================================
// gb.middleware.postgres : config — DbType/DbConfig 与默认端口
// ============================================================================
module;
#include <cstdint>
#include <string>
#include <cstddef>

export module gb.middleware.postgres : config;
import gb.base.define;
import gb.net.base;
export {
namespace gb
{

enum class DbType : uint8_t
{
    POSTGRESQL
};

/// 数据库连接配置。
struct DbConfig
{
    std::string host     = "127.0.0.1";
    uint16_t    port     = 0;          // 0 = 使用默认端口
    std::string user;
    std::string password;
    std::string database;
    /// 环境 schema（dev/test/prod）。非空时连接串带 options=-csearch_path=<schema>，
    /// 裸表名 SQL 自动落到该 schema；自动重连也带着（TryReconnectOnIo 用 config_ 重建）。
    std::string schema;
    bool        use_ssl  = false;

    int connect_timeout_sec = 5;
    int query_timeout_sec   = 10;

    /// 每个 database 的连接组大小（>=1）。1 = 与旧行为一致的单连接；
    /// 由 PgConnectionGroup 使用，与下面协程版 DbConnectionPool 的参数互不干扰。
    size_t pool_size = 1;

    size_t min_pool_size = 4;
    size_t max_pool_size = 32;

    /// 默认端口：PG=5432
    static uint16_t DefaultPort(DbType /*type*/) noexcept
    {
        return 5432;
    }
};

/// DbConfig → libpq conninfo 的纯映射（不碰网络，可独立单测）。
/// 非空 schema 会写成 options=-csearch_path=<schema>，连接建立即完成 dev/test/prod 隔离；
/// 自动重连复用 config_ 重建连接串，因此也带上同一个 schema。
std::string BuildPgConnString(const DbConfig& cfg);

} // namespace gb
} // export
