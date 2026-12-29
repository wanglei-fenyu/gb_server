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
#include <utility>
#include <cstdint>
#include <asio.hpp>
#include <asio/error.hpp>
#include <async_simple/Future.h>
#include <async_simple/Promise.h>
#include <async_simple/coro/Lazy.h>
#include <asio/steady_timer.hpp>
#include <concurrentqueue.h>
#include <atomic>
#include <chrono>
#include <functional>
#include <queue>
#include <cstddef>
module gb.middleware.postgres;
import gb.base.define;
import gb.base.handoff;
import gb.base.log;
import gb.base.metrics;
import gb.base.trace;
import gb.net.base;
// 协程接口：查询/执行与事务（基于异步管道）。
// 完成回调在 PG/Asio 线程触发，统一经 gb::CallbackAwaiter 回投到发起协程的 Worker 线程恢复。

namespace gb
{

// =========================================================================
// 查询 — 基于异步管道
// =========================================================================

async_simple::coro::Lazy<DbResult> PgConnection::Query(std::string_view sql)
{
    auto self = shared_from_this();
    std::string sql_str(sql);

    co_return co_await gb::CallbackAwaiter<DbResult>(
        [this, self, sql = std::move(sql_str)](std::function<void(DbResult)> done) mutable {
            Asio::post(io_ctx_, [this, self, sql = std::move(sql),
                                 done = std::move(done)]() mutable {
                StartSend(
                    [sql = std::move(sql)](PGconn* conn) -> bool {
                        return PQsendQuery(conn, sql.c_str()) == 1;
                    },
                    [done = std::move(done)](DbResult result) mutable {
                        done(std::move(result));
                    });
            });
        });
}

async_simple::coro::Lazy<DbResult> PgConnection::Query(
    std::string_view sql, const std::vector<DbValue>& params)
{
    auto self = shared_from_this();
    // 准备工作：转换参数（在调用线程上完成）
    auto sql_str = std::make_shared<std::string>(sql);
    auto params_copy = std::make_shared<std::vector<DbValue>>(params);

    co_return co_await gb::CallbackAwaiter<DbResult>(
        [this, self, sql_str, params_copy](std::function<void(DbResult)> done) mutable {
            Asio::post(io_ctx_, [this, self, sql_str, params_copy,
                                 done = std::move(done)]() mutable {
                // 将 DbValue 转换为 libpq 参数
                std::vector<const char*> values;
                std::vector<int>         lengths;
                std::vector<int>         formats;
                std::vector<std::string> temp_strs;

                values.reserve(params_copy->size());
                lengths.reserve(params_copy->size());
                formats.reserve(params_copy->size());
                temp_strs.reserve(params_copy->size());

                for (const auto& p : *params_copy) {
                    formats.push_back(0); // 文本格式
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
                            case DbFieldType::STRING: {
                                temp_strs.emplace_back(p.as_string());
                                break;
                            }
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

                // 注意：temp_strs 必须在 StartSend 期间保持存活
                auto temp_holder = std::make_shared<std::vector<std::string>>(std::move(temp_strs));

                StartSend(
                    [sql = *sql_str, temp_holder,
                     n_params = static_cast<int>(params_copy->size()),
                     values, lengths, formats](PGconn* conn) -> bool {
                        return PQsendQueryParams(conn, sql.c_str(),
                            n_params, nullptr, values.data(),
                            lengths.data(), formats.data(), 0) == 1;
                    },
                    [done = std::move(done)](DbResult result) mutable {
                        done(std::move(result));
                    });
            });
        });
}

async_simple::coro::Lazy<uint64_t> PgConnection::Execute(std::string_view sql)
{
    auto self = shared_from_this();
    std::string sql_str(sql);

    co_return co_await gb::CallbackAwaiter<uint64_t>(
        [this, self, sql = std::move(sql_str)](std::function<void(uint64_t)> done) mutable {
            Asio::post(io_ctx_, [this, self, sql = std::move(sql),
                                 done = std::move(done)]() mutable {
                StartSend(
                    [sql = std::move(sql)](PGconn* conn) -> bool {
                        return PQsendQuery(conn, sql.c_str()) == 1;
                    },
                    [done = std::move(done)](DbResult result) mutable {
                        uint64_t affected = result.is_ok() ? result.affected_rows() : 0;
                        done(affected);
                    });
            });
        });
}

// =========================================================================
// 事务
// =========================================================================

async_simple::coro::Lazy<void> PgConnection::Begin()
{
    auto self = shared_from_this();
    co_await gb::CallbackAwaiter<void>(
        [this, self](std::function<void()> done) mutable {
            Asio::post(io_ctx_, [this, self, done = std::move(done)]() mutable {
                StartSend(
                    [](PGconn* conn) -> bool {
                        return PQsendQuery(conn, "BEGIN") == 1;
                    },
                    [done = std::move(done)](DbResult) mutable {
                        done();
                    });
            });
        });
}

async_simple::coro::Lazy<void> PgConnection::Commit()
{
    auto self = shared_from_this();
    co_await gb::CallbackAwaiter<void>(
        [this, self](std::function<void()> done) mutable {
            Asio::post(io_ctx_, [this, self, done = std::move(done)]() mutable {
                StartSend(
                    [](PGconn* conn) -> bool {
                        return PQsendQuery(conn, "COMMIT") == 1;
                    },
                    [done = std::move(done)](DbResult) mutable {
                        done();
                    });
            });
        });
}

async_simple::coro::Lazy<void> PgConnection::Rollback()
{
    auto self = shared_from_this();
    co_await gb::CallbackAwaiter<void>(
        [this, self](std::function<void()> done) mutable {
            Asio::post(io_ctx_, [this, self, done = std::move(done)]() mutable {
                StartSend(
                    [](PGconn* conn) -> bool {
                        return PQsendQuery(conn, "ROLLBACK") == 1;
                    },
                    [done = std::move(done)](DbResult) mutable {
                        done();
                    });
            });
        });
}

} // namespace gb
