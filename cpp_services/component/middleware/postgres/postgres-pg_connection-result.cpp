module;
#include <async_simple/coro/FutureAwaiter.h>
#include <libpq-fe.h>
#include <algorithm>
#include <cstring>
#include <sstream>

#include <string>
#include <vector>
#include <utility>
#include <cstdint>
#include <cstddef>
#include <asio.hpp>
#include <asio/error.hpp>
#include <asio/steady_timer.hpp>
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
module gb.middleware.postgres;
import gb.base.define;
import gb.base.log;
import gb.base.metrics;
import gb.base.trace;
import gb.net.base;
// 结果解析：PGresult → DbResult / DbValue。

namespace gb
{

// =========================================================================
// 结果解析
// =========================================================================

DbResult PgConnection::ParseResult(PGresult* res)
{
    auto status = PQresultStatus(res);

    if (status == PGRES_TUPLES_OK) {
        // SELECT / RETURNING — 行结果集
        int n_rows = PQntuples(res);
        int n_cols = PQnfields(res);
        std::vector<DbRow> rows;
        rows.reserve(static_cast<size_t>(n_rows));

        for (int r = 0; r < n_rows; ++r) {
            std::vector<DbField> fields;
            fields.reserve(static_cast<size_t>(n_cols));
            for (int c = 0; c < n_cols; ++c) {
                const char* name  = PQfname(res, c);
                Oid         oid   = PQftype(res, c);
                if (PQgetisnull(res, r, c)) {
                    fields.emplace_back(name, DbValue(nullptr));
                } else {
                    fields.emplace_back(name, ToDbValue(PQgetvalue(res, r, c), oid));
                }
            }
            rows.emplace_back(std::move(fields));
        }
        return DbResult::Rows(std::move(rows), static_cast<uint32_t>(n_cols));
    }

    if (status == PGRES_COMMAND_OK) {
        // INSERT / UPDATE / DELETE 命令
        const char* affected_str = PQcmdTuples(res);
        uint64_t affected = 0;
        if (affected_str && affected_str[0] != '\0')
            affected = std::stoull(affected_str);

        Oid oid = PQoidValue(res);
        return DbResult::AffectedRows(affected, oid != InvalidOid ? oid : 0);
    }

    // 错误
    return DbResult::Error(PQresultErrorMessage(res), static_cast<int>(status));
}

DbValue PgConnection::ToDbValue(const char* value, Oid type_oid)
{
    if (!value)
        return DbValue(nullptr);

    switch (type_oid) {
        case 16:   // bool
            return DbValue(value[0] == 't');
        case 20:   // int8（int64）
        case 21:   // int2（int16）
        case 23:   // int4（int32）
            return DbValue(static_cast<int64_t>(std::atoll(value)));
        case 700:  // float4
            return DbValue(static_cast<float>(std::atof(value)));
        case 701:  // float8
            return DbValue(std::atof(value));
        case 1700: // numeric — 作为字符串保留
            [[fallthrough]];
        default:
            return DbValue(std::string(value));
    }
}

} // namespace gb
