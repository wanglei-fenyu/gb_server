module;
#include <sstream>

#include <string>
#include <asio.hpp>
#include <asio/error.hpp>
#include <asio/steady_timer.hpp>
#include <libpq-fe.h>
#include <cstdint>
#include <vector>
#include <string_view>
#include <memory>
#include <async_simple/coro/Lazy.h>
#include <async_simple/Future.h>
#include <async_simple/Promise.h>
#include <concurrentqueue.h>
#include <atomic>
#include <chrono>
#include <functional>
#include <queue>
#include <cstddef>
module gb.middleware.postgres;
import gb.base.define;
import gb.net.base;
// ============================================================================
// cpp_services/component/middleware/postgres/postgres-config.cpp — DbConfig → libpq conninfo 的纯映射
//
// 从 PgConnection 里抽出的纯函数：连接串拼装不依赖连接状态 / IO 上下文，
// 独立出来后可直接单测（守护 schema 环境隔离与默认端口等契约）。
// ============================================================================


namespace gb
{

std::string BuildPgConnString(const DbConfig& cfg)
{
    std::ostringstream ss;
    ss << "host=" << cfg.host;
    ss << " port=" << (cfg.port > 0 ? cfg.port : DbConfig::DefaultPort(DbType::POSTGRESQL));
    ss << " user=" << cfg.user;
    ss << " password=" << cfg.password;
    ss << " dbname=" << cfg.database;
    ss << " connect_timeout=" << cfg.connect_timeout_sec;
    if (cfg.use_ssl)
        ss << " sslmode=require";
    else
        ss << " sslmode=disable";
    // 连接建立即生效的环境隔离：dev/test/prod 各一套表，SQL 无需写 schema 前缀。
    // 值已由调用方过标识符白名单，不含空格，可直接放进 conninfo。
    if (!cfg.schema.empty())
        ss << " options=-csearch_path=" << cfg.schema;
    return ss.str();
}

} // namespace gb
