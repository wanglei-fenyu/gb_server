module;
#include <async_simple/coro/FutureAwaiter.h>
#include <libpq-fe.h>
#include <algorithm>
#include <cstring>
#include <sstream>

#include <string>
#include <string_view>
#include <vector>
#include <memory>
#include <functional>
#include <utility>
#include <cstdint>
#include <asio.hpp>
#include <asio/error.hpp>
#include <asio/steady_timer.hpp>
#include <async_simple/coro/Lazy.h>
#include <async_simple/Future.h>
#include <async_simple/Promise.h>
#include <concurrentqueue.h>
#include <atomic>
#include <chrono>
#include <queue>
#include <cstddef>
module gb.middleware.postgres;
import gb.base.define;
import gb.base.log;
import gb.base.metrics;
import gb.base.trace;
import gb.net.base;
// 异步回调 API：供 Lua 桥接使用，IO 线程从不阻塞。

namespace gb
{

// =========================================================================
// 异步回调 API — 非阻塞，IO 线程从不阻塞
// =========================================================================

void PgConnection::AsyncConnect(const DbConfig& cfg, std::function<void(bool)> callback)
{
    callback = gb::trace::WrapCallback(std::move(callback));
    auto self = shared_from_this();
    Asio::post(io_ctx_, [this, self, cfg, cb = std::move(callback)]() mutable {
        bool ok = ConnectSync(cfg);
        if (!ok)
            ScheduleReconnectOnIo();
        cb(ok);
    });
}

void PgConnection::AsyncClose(std::function<void()> callback)
{
    callback = gb::trace::WrapCallback(std::move(callback));
    auto self = shared_from_this();
    Asio::post(io_ctx_, [this, self, cb = std::move(callback)]() mutable {
        CloseSync();
        cb();
    });
}

void PgConnection::AsyncQuery(std::string_view sql, std::function<void(DbResult)> callback)
{
    callback = gb::trace::WrapCallback(std::move(callback));
    auto self = shared_from_this();
    std::string sql_str(sql);
    Asio::post(io_ctx_, [this, self, sql = std::move(sql_str),
                                cb = std::move(callback)]() mutable {
        StartSend(
            [sql = std::move(sql)](PGconn* conn) -> bool {
                return PQsendQuery(conn, sql.c_str()) == 1;
            },
            [cb = std::move(cb)](DbResult result) mutable {
                cb(std::move(result));
            });
    });
}

void PgConnection::AsyncQuery(std::string_view sql, const std::vector<DbValue>& params,
                              std::function<void(DbResult)> callback)
{
    callback = gb::trace::WrapCallback(std::move(callback));
    auto self = shared_from_this();
    auto sql_str  = std::make_shared<std::string>(sql);
    auto params_copy = std::make_shared<std::vector<DbValue>>(params);

    Asio::post(io_ctx_, [this, self, sql_str, params_copy,
                                cb = std::move(callback)]() mutable {
        // 转换参数
        std::vector<const char*> values;
        std::vector<int>         lengths;
        std::vector<int>         formats;
        std::vector<std::string> temp_strs;

        values.reserve(params_copy->size());
        lengths.reserve(params_copy->size());
        formats.reserve(params_copy->size());
        temp_strs.reserve(params_copy->size());

        for (const auto& p : *params_copy) {
            formats.push_back(0);
            if (p.is_null()) {
                values.push_back(nullptr);
                lengths.push_back(0);
            } else {
                switch (p.type()) {
                    case DbFieldType::BOOL:
                        temp_strs.push_back(p.as_bool() ? "t" : "f");
                        break;
                    case DbFieldType::INT8:
                        temp_strs.push_back(std::to_string(p.as_int8()));
                        break;
                    case DbFieldType::INT16:
                        temp_strs.push_back(std::to_string(p.as_int16()));
                        break;
                    case DbFieldType::INT32:
                        temp_strs.push_back(std::to_string(p.as_int32()));
                        break;
                    case DbFieldType::INT64:
                        temp_strs.push_back(std::to_string(p.as_int64()));
                        break;
                    case DbFieldType::UINT64:
                        temp_strs.push_back(std::to_string(p.as_uint64()));
                        break;
                    case DbFieldType::FLOAT:
                        temp_strs.push_back(std::to_string(p.as_float()));
                        break;
                    case DbFieldType::DOUBLE:
                        temp_strs.push_back(std::to_string(p.as_double()));
                        break;
                    case DbFieldType::STRING:
                        temp_strs.emplace_back(p.as_string());
                        break;
                    // 复杂类型（TIMESTAMP/UUID/JSON/INET 等）按 DbValue(str, type)
                    // 构造时值已存于 str_val_，作为文本参数原样发送，
                    // 由 PG 服务端按目标列类型做输入转换。
                    default:
                        temp_strs.emplace_back(p.as_string());
                        break;
                }
                values.push_back(temp_strs.back().c_str());
                lengths.push_back(static_cast<int>(temp_strs.back().size()));
            }
        }

        auto temp_holder = std::make_shared<std::vector<std::string>>(std::move(temp_strs));

        StartSend(
            [sql = *sql_str, temp_holder,
             n_params = static_cast<int>(params_copy->size()),
             values, lengths, formats](PGconn* conn) -> bool {
                return PQsendQueryParams(conn, sql.c_str(),
                    n_params, nullptr, values.data(),
                    lengths.data(), formats.data(), 0) == 1;
            },
            [cb = std::move(cb)](DbResult result) mutable {
                cb(std::move(result));
            });
    });
}

void PgConnection::AsyncExecute(std::string_view sql, std::function<void(uint64_t)> callback)
{
    callback = gb::trace::WrapCallback(std::move(callback));
    auto self = shared_from_this();
    std::string sql_str(sql);
    Asio::post(io_ctx_, [this, self, sql = std::move(sql_str),
                                cb = std::move(callback)]() mutable {
        StartSend(
            [sql = std::move(sql)](PGconn* conn) -> bool {
                return PQsendQuery(conn, sql.c_str()) == 1;
            },
            [cb = std::move(cb)](DbResult result) mutable {
                cb(result.is_ok() ? result.affected_rows() : 0);
            });
    });
}

void PgConnection::AsyncBegin(std::function<void(bool)> callback)
{
    callback = gb::trace::WrapCallback(std::move(callback));
    auto self = shared_from_this();
    Asio::post(io_ctx_, [this, self, cb = std::move(callback)]() mutable {
        StartSend(
            [](PGconn* conn) -> bool {
                return PQsendQuery(conn, "BEGIN") == 1;
            },
            [cb = std::move(cb)](DbResult result) mutable {
                cb(result.is_ok());
            });
    });
}

void PgConnection::AsyncCommit(std::function<void(bool)> callback)
{
    callback = gb::trace::WrapCallback(std::move(callback));
    auto self = shared_from_this();
    Asio::post(io_ctx_, [this, self, cb = std::move(callback)]() mutable {
        StartSend(
            [](PGconn* conn) -> bool {
                return PQsendQuery(conn, "COMMIT") == 1;
            },
            [cb = std::move(cb)](DbResult result) mutable {
                cb(result.is_ok());
            });
    });
}

void PgConnection::AsyncRollback(std::function<void(bool)> callback)
{
    callback = gb::trace::WrapCallback(std::move(callback));
    auto self = shared_from_this();
    Asio::post(io_ctx_, [this, self, cb = std::move(callback)]() mutable {
        StartSend(
            [](PGconn* conn) -> bool {
                return PQsendQuery(conn, "ROLLBACK") == 1;
            },
            [cb = std::move(cb)](DbResult result) mutable {
                cb(result.is_ok());
            });
    });
}

} // namespace gb
