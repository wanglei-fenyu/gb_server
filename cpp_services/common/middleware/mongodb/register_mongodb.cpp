module;
#include <source_location>
#include <cmath>
#include <memory>
#include <string>
#include <utility>

#include <vector>
#include <functional>
#include <cstdint>
#include <cstddef>
#include <optional>
#include <sol/sol.hpp>
#include <lua.hpp>
#include <bsoncxx/array/value.hpp>
#include <bsoncxx/document/value.hpp>
#include <asio.hpp>
#include <asio/error.hpp>
#include <bsoncxx/array/view.hpp>
#include <bsoncxx/document/view.hpp>
#include <bsoncxx/types/bson_value/view.hpp>
#include <mutex>
#include <thread>
module gb.assembly.middleware;
import gb.base.define;
import gb.base.log;
import gb.middleware.mongodb;
import gb.middleware.redis;
import gb.net.io;
import gb.runtime.worker;
import gb.script.core;
// MongoDB Lua API 注册：mongo 全局表的异步回调接口 + Lua 协程 Await。
// 风格与 register_redis.cpp / register_postgresql.cpp 对齐：
//   - 所有异步回调形如 callback(err, result)，err="" 成功，回调在发起 Worker 线程执行
//   - 回调桥：WorkerWeakPtr + sol::main_function + Worker::Post（同 Redis LuaCbBridge）
//   - 输入表在调用线程转 BSON；结果在 Worker 线程转 Lua 表
//   - Await 为纯 Lua 包装，内部调用 Async<Method> 并 yield/resume
//
// 库名（database）不由配置固定，而由业务调用时定义：
//   - mongo.Use(db) 设置当前 Worker 的默认库（存在该 Worker 自己的 Lua 状态里，互不影响）
//   - mongo.Database() 读取当前默认库；mongo.Db(db) 返回绑定该库的句柄表
//   - mongo.Db(db) 句柄上的 Async* / Await 固定使用该库，不受 mongo.Use 影响
// 未设置库（且未用句柄）时异步调用立即回调错误，不会挂起 Await。



namespace
{

using gb::MongoAggregateOptions;
using gb::MongoBulkOp;
using gb::MongoBulkOpKind;
using gb::MongoBulkResult;
using gb::MongoConfig;
using gb::MongoFindOneAndModifyOptions;
using gb::MongoFindOptions;
using gb::MongoIndexSpec;
using gb::MongoInsertManyResult;
using gb::MongoUpdateResult;
using gb::MongoStatus;
using gb::mongo::BsonDocumentToLua;
using gb::mongo::LuaToBsonArray;
using gb::mongo::LuaToBsonDocument;

/// Lua 回调桥：把 op 线程结果投回发起 Worker 线程执行。
/// main_function 保证回调归一化到主 lua_State（避免协程栈导致的 resume 死锁）。
struct LuaMongoBridge
{
    gb::WorkerWeakPtr                   worker;
    std::shared_ptr<sol::main_function> cb;

    static std::shared_ptr<LuaMongoBridge> Create(gb::WorkerPtr w, sol::main_function fn)
    {
        auto b  = std::make_shared<LuaMongoBridge>();
        b->worker = std::move(w);
        b->cb     = std::make_shared<sol::main_function>(std::move(fn));
        return b;
    }

    /// fn 在 Worker 线程执行，参数为 main_function&，返回值必须为 protected_function_result。
    template <typename Fn>
    void PostAndInvoke(Fn&& fn) const
    {
        auto w = worker.lock();
        if (!w || !cb)
            return;
        auto cb_ptr = cb;
        w->Post([cb_ptr, fn = std::forward<Fn>(fn)]() mutable {
            if (!cb_ptr || !cb_ptr->valid())
                return;
            auto res = fn(*cb_ptr);
            if (!res.valid())
            {
                sol::error e = res;
                gb::log::Error(std::source_location::current(), "[MongoDB] lua callback error: {}", e.what());
            }
        });
    }
};

struct ArgReader
{
    lua_State*       L;
    sol::variadic_args va;
    std::string      err;

    bool IsType(size_t i, sol::type t) const
    {
        if (i >= va.size())
            return false;
        sol::object o = va[i];
        return o.get_type() == t;
    }
    sol::object ObjectAt(size_t i) const
    {
        sol::object o = va[i];
        return o;
    }
    sol::main_function CbAt(size_t i) const
    {
        sol::main_function fn = va[i].as<sol::main_function>();
        return fn;
    }
    bool ToDoc(size_t i, const char* what, std::optional<bsoncxx::document::value>& out)
    {
        sol::object o = va[i];
        if (o.get_type() != sol::type::table)
        {
            err = std::string(what) + " must be a table";
            return false;
        }
        sol::stack::push(L, o);
        const int idx = lua_gettop(L);
        bool ok = LuaToBsonDocument(L, idx, out, err);
        lua_pop(L, 1);
        if (!ok)
            err = std::string(what) + ": " + err;
        return ok;
    }

    /// 转 BSON array（聚合 pipeline / 更新 pipeline 等；空表 = 空数组）
    bool ToArray(size_t i, const char* what, std::optional<bsoncxx::array::value>& out)
    {
        sol::object o = va[i];
        if (o.get_type() != sol::type::table)
        {
            err = std::string(what) + " must be a table";
            return false;
        }
        sol::stack::push(L, o);
        const int idx = lua_gettop(L);
        bool ok = LuaToBsonArray(L, idx, out, err);
        lua_pop(L, 1);
        if (!ok)
            err = std::string(what) + ": " + err;
        return ok;
    }

    /// update 参数：document 形态（$set/...）或数组形态（pipeline，如 { { $set = ... } }）
    bool ToUpdate(size_t i, std::optional<bsoncxx::document::value>& doc,
                  std::optional<bsoncxx::array::value>& pipeline)
    {
        sol::object o = va[i];
        if (o.get_type() != sol::type::table)
        {
            err = "update must be a table";
            return false;
        }
        sol::stack::push(L, o);
        const int idx = lua_gettop(L);
        std::string derr;
        if (LuaToBsonDocument(L, idx, doc, derr))
        {
            lua_pop(L, 1);
            return true;
        }
        if (!LuaToBsonArray(L, idx, pipeline, derr))
        {
            lua_pop(L, 1);
            err = "update: " + derr;
            return false;
        }
        lua_pop(L, 1);
        return true;
    }
};

/// 「查找单文档」结果回调：成功时返回文档表，无匹配返回 nil
std::function<void(MongoStatus, std::optional<bsoncxx::document::value>)> MakeDocReply(
    const std::shared_ptr<LuaMongoBridge>& bridge)
{
    return [bridge](MongoStatus st, std::optional<bsoncxx::document::value> doc) {
        bridge->PostAndInvoke(
            [st = std::move(st), doc = std::move(doc)](sol::main_function& cb) {
                lua_State* L = cb.lua_state();
                if (!st.ok())
                    return cb(st.message, sol::lua_nil);
                if (!doc)
                    return cb("", sol::lua_nil);
                return cb("", BsonDocumentToLua(L, doc->view()));
            });
    };
}

/// 校验传入的库名（raw 层）；空串表示业务未设置库。
bool CheckDbName(const std::string& db, std::string& err)
{
    if (db.empty())
    {
        err = "database not set (call mongo.Use(db) or use mongo.Db(db))";
        return false;
    }
    return gb::ValidateDatabaseName(db, err);
}

bool ParseFindOptions(const sol::table& tbl, MongoFindOptions& opts, std::string& err)
{
    lua_State* L = tbl.lua_state();
    auto read_int = [&](const char* key, int64_t& out) -> bool {
        sol::object o = tbl.get<sol::object>(key);
        if (o == sol::lua_nil)
            return true;
        if (o.is<int64_t>())
        {
            out = o.as<int64_t>();
        }
        else if (o.is<double>())
        {
            const double d = o.as<double>();
            if (d < 0 || d != std::floor(d))
            {
                err = std::string("mongo find option '") + key + "' must be non-negative integer";
                return false;
            }
            out = static_cast<int64_t>(d);
        }
        else
        {
            err = std::string("mongo find option '") + key + "' must be integer";
            return false;
        }
        if (out < 0)
        {
            err = std::string("mongo find option '") + key + "' must be non-negative";
            return false;
        }
        return true;
    };
    if (!read_int("limit", opts.limit) || !read_int("skip", opts.skip))
        return false;

    auto read_doc = [&](const char* key, std::optional<bsoncxx::document::value>& out) -> bool {
        sol::object o = tbl.get<sol::object>(key);
        if (o == sol::lua_nil)
            return true;
        if (o.get_type() != sol::type::table)
        {
            err = std::string("mongo find option '") + key + "' must be a table";
            return false;
        }
        sol::stack::push(L, o);
        const int idx = lua_gettop(L);
        bool ok = LuaToBsonDocument(L, idx, out, err);
        lua_pop(L, 1);
        if (!ok)
            err = std::string("mongo find option '") + key + "': " + err;
        return ok;
    };
    if (!read_doc("sort", opts.sort) || !read_doc("projection", opts.projection))
        return false;
    return true;
}

/// 解析可选的 opts 表：{ upsert = true } 或 find 选项
bool ParseUpsertOpts(const sol::object& obj, bool& upsert, std::string& err)
{
    if (obj == sol::lua_nil)
        return true;
    if (obj.get_type() != sol::type::table)
    {
        err = "mongo opts must be a table";
        return false;
    }
    sol::table tbl = obj.as<sol::table>();
    sol::object u  = tbl.get<sol::object>("upsert");
    if (u == sol::lua_nil)
        return true;
    if (u.get_type() != sol::type::boolean)
    {
        err = "mongo opts.upsert must be boolean";
        return false;
    }
    upsert = u.as<bool>();
    return true;
}

bool ParseLuaConfig(const sol::table& cfg, MongoConfig& out, std::string& err)
{
    auto read_str = [&](const char* key, std::string& val) -> bool {
        sol::object o = cfg.get<sol::object>(key);
        if (o == sol::lua_nil)
            return true;
        if (o.get_type() != sol::type::string)
        {
            err = std::string(key) + " must be string";
            return false;
        }
        val = o.as<std::string>();
        return true;
    };
    auto read_int = [&](const char* key, int& val) -> bool {
        sol::object o = cfg.get<sol::object>(key);
        if (o == sol::lua_nil)
            return true;
        if (o.is<int64_t>())
        {
            val = static_cast<int>(o.as<int64_t>());
            return true;
        }
        if (o.is<double>())
        {
            const double d = o.as<double>();
            if (d == std::floor(d))
            {
                val = static_cast<int>(d);
                return true;
            }
        }
        err = std::string(key) + " must be integer";
        return false;
    };

    out = MongoConfig{};
    if (!read_str("host", out.host) || !read_str("user", out.user) ||
        !read_str("password", out.password) || !read_str("auth_source", out.auth_source))
        return false;

    int port = out.port, pool_size = out.pool_size, op_threads = out.op_threads,
        queue_capacity = out.queue_capacity, connect_timeout = out.connect_timeout_ms,
        selection_timeout = out.server_selection_timeout_ms, socket_timeout = out.socket_timeout_ms;
    if (!read_int("port", port) || !read_int("pool_size", pool_size) ||
        !read_int("op_threads", op_threads) || !read_int("queue_capacity", queue_capacity) ||
        !read_int("connect_timeout_ms", connect_timeout) ||
        !read_int("server_selection_timeout_ms", selection_timeout) ||
        !read_int("socket_timeout_ms", socket_timeout))
        return false;

    if (out.host.empty())
    {
        err = "host must not be empty";
        return false;
    }
    if (port < 1 || port > 65535)
    {
        err = "port out of range 1..65535";
        return false;
    }
    if (pool_size < 1 || pool_size > 64)
    {
        err = "pool_size out of range 1..64";
        return false;
    }
    if (op_threads < 1 || op_threads > 16)
    {
        err = "op_threads out of range 1..16";
        return false;
    }
    if (queue_capacity < 1 || queue_capacity > 65536)
    {
        err = "queue_capacity out of range 1..65536";
        return false;
    }
    if (connect_timeout < 100 || connect_timeout > 600000)
    {
        err = "connect_timeout_ms out of range 100..600000";
        return false;
    }
    if (selection_timeout < 100 || selection_timeout > 600000)
    {
        err = "server_selection_timeout_ms out of range 100..600000";
        return false;
    }
    if (socket_timeout < 100 || socket_timeout > 600000)
    {
        err = "socket_timeout_ms out of range 100..600000";
        return false;
    }
    out.port                         = static_cast<uint16_t>(port);
    out.pool_size                    = pool_size;
    out.op_threads                   = op_threads;
    out.queue_capacity               = queue_capacity;
    out.connect_timeout_ms           = connect_timeout;
    out.server_selection_timeout_ms  = selection_timeout;
    out.socket_timeout_ms            = socket_timeout;
    return true;
}

/// 立即在 Worker 线程回调错误（输入校验失败等，尚未进入 op 线程）
template <typename T>
void ReplyError(const std::shared_ptr<LuaMongoBridge>& bridge, std::string err, T fallback)
{
    bridge->PostAndInvoke([err = std::move(err), fallback](sol::main_function& cb) {
        return cb(err, fallback);
    });
}

sol::table UpdateResultToLua(lua_State* L, const MongoUpdateResult& r)
{
    sol::table t    = sol::state_view(L).create_table();
    t["matched"]    = r.matched;
    t["modified"]   = r.modified;
    t["upserted"]   = r.upserted;
    return t;
}

sol::table InsertManyResultToLua(lua_State* L, const MongoInsertManyResult& r)
{
    sol::table t   = sol::state_view(L).create_table();
    t["inserted"]  = r.inserted;
    sol::table ids = sol::state_view(L).create_table();
    for (size_t i = 0; i < r.ids.size(); ++i)
        ids[i + 1] = r.ids[i];
    t["ids"] = std::move(ids);
    return t;
}

/// 解析可选的批量插入选项：{ ordered = false }（默认 ordered=true）
bool ParseInsertManyOpts(const sol::object& obj, bool& ordered, std::string& err)
{
    if (obj == sol::lua_nil)
        return true;
    if (obj.get_type() != sol::type::table)
    {
        err = "mongo opts must be a table";
        return false;
    }
    sol::table  tbl = obj.as<sol::table>();
    sol::object o   = tbl.get<sol::object>("ordered");
    if (o == sol::lua_nil)
        return true;
    if (o.get_type() != sol::type::boolean)
    {
        err = "mongo opts.ordered must be boolean";
        return false;
    }
    ordered = o.as<bool>();
    return true;
}

/// 解析聚合选项：{ allow_disk_use = true, batch_size = 1000 }
bool ParseAggregateOpts(const sol::object& obj, MongoAggregateOptions& opts, std::string& err)
{
    if (obj == sol::lua_nil)
        return true;
    if (obj.get_type() != sol::type::table)
    {
        err = "mongo opts must be a table";
        return false;
    }
    sol::table  tbl = obj.as<sol::table>();
    sol::object du  = tbl.get<sol::object>("allow_disk_use");
    if (du != sol::lua_nil)
    {
        if (du.get_type() != sol::type::boolean)
        {
            err = "mongo opts.allow_disk_use must be boolean";
            return false;
        }
        opts.allow_disk_use = du.as<bool>();
    }
    sol::object bs = tbl.get<sol::object>("batch_size");
    if (bs != sol::lua_nil)
    {
        int64_t v = 0;
        if (bs.is<int64_t>())
            v = bs.as<int64_t>();
        else if (bs.is<double>() && bs.as<double>() == std::floor(bs.as<double>()))
            v = static_cast<int64_t>(bs.as<double>());
        else
        {
            err = "mongo opts.batch_size must be integer";
            return false;
        }
        if (v < 0 || v > 2147483647LL)
        {
            err = "mongo opts.batch_size out of range";
            return false;
        }
        opts.batch_size = static_cast<int32_t>(v);
    }
    return true;
}

/// 解析索引选项：{ name = "...", unique = true, sparse = true }
bool ParseIndexOptions(const sol::table& tbl, std::string& name, bool& unique, bool& sparse,
                       std::string& err)
{
    sol::object n = tbl.get<sol::object>("name");
    if (n != sol::lua_nil)
    {
        if (n.get_type() != sol::type::string)
        {
            err = "index opts.name must be string";
            return false;
        }
        name = n.as<std::string>();
    }
    auto read_bool = [&](const char* key, bool& out) -> bool {
        sol::object o = tbl.get<sol::object>(key);
        if (o == sol::lua_nil)
            return true;
        if (o.get_type() != sol::type::boolean)
        {
            err = std::string("index opts.") + key + " must be boolean";
            return false;
        }
        out = o.as<bool>();
        return true;
    };
    return read_bool("unique", unique) && read_bool("sparse", sparse);
}

/// 解析文档数组：[ { ... }, { ... } ]（批量插入）
bool ParseDocList(const sol::object& obj, std::vector<bsoncxx::document::value>& out,
                  std::string& err)
{
    if (obj.get_type() != sol::type::table)
    {
        err = "documents must be a table";
        return false;
    }
    lua_State*   L   = obj.lua_state();
    sol::table   arr = obj.as<sol::table>();
    sol::stack::push(L, arr);
    const size_t len = lua_rawlen(L, -1);
    lua_pop(L, 1);
    if (len == 0)
    {
        err = "documents must be a non-empty array";
        return false;
    }
    for (size_t i = 1; i <= len; ++i)
    {
        sol::object item = arr.get<sol::object>(i);
        if (item.get_type() != sol::type::table)
        {
            err = "documents[" + std::to_string(i) + "] must be a table";
            return false;
        }
        sol::stack::push(L, item);
        std::optional<bsoncxx::document::value> d;
        std::string derr;
        bool ok = LuaToBsonDocument(L, lua_gettop(L), d, derr);
        lua_pop(L, 1);
        if (!ok)
        {
            err = "documents[" + std::to_string(i) + "]: " + derr;
            return false;
        }
        out.push_back(std::move(*d));
    }
    return true;
}

/// 解析索引定义数组：[ { keys = {...}, name = "...", unique = true }, ... ]
bool ParseIndexSpecList(const sol::object& obj, std::vector<MongoIndexSpec>& out,
                        std::string& err)
{
    if (obj.get_type() != sol::type::table)
    {
        err = "indexes must be a table";
        return false;
    }
    lua_State*   L   = obj.lua_state();
    sol::table   arr = obj.as<sol::table>();
    sol::stack::push(L, arr);
    const size_t len = lua_rawlen(L, -1);
    lua_pop(L, 1);
    if (len == 0)
    {
        err = "indexes must be a non-empty array";
        return false;
    }
    for (size_t i = 1; i <= len; ++i)
    {
        sol::object item = arr.get<sol::object>(i);
        if (item.get_type() != sol::type::table)
        {
            err = "indexes[" + std::to_string(i) + "] must be a table";
            return false;
        }
        sol::table  spec_tbl = item.as<sol::table>();
        sol::object keys_obj = spec_tbl.get<sol::object>("keys");
        if (keys_obj.get_type() != sol::type::table)
        {
            err = "indexes[" + std::to_string(i) + "].keys must be a table";
            return false;
        }
        sol::stack::push(L, keys_obj);
        std::optional<bsoncxx::document::value> keys;
        std::string kerr;
        bool ok = LuaToBsonDocument(L, lua_gettop(L), keys, kerr);
        lua_pop(L, 1);
        if (!ok)
        {
            err = "indexes[" + std::to_string(i) + "].keys: " + kerr;
            return false;
        }
        std::string name;
        bool        unique = false, sparse = false;
        if (!ParseIndexOptions(spec_tbl, name, unique, sparse, err))
        {
            err = "indexes[" + std::to_string(i) + "]: " + err;
            return false;
        }
        out.emplace_back(std::move(*keys), std::move(name), unique, sparse);
    }
    return true;
}

/// 解析 findOneAndUpdate / findOneAndReplace / findOneAndDelete 选项：
/// { return_document = "before"|"after"|true|false, return_after = true,
///   upsert = true, sort = {...}, projection = {...} }
bool ParseModifyOpts(const sol::object& obj, MongoFindOneAndModifyOptions& opts, std::string& err)
{
    if (obj == sol::lua_nil)
        return true;
    if (obj.get_type() != sol::type::table)
    {
        err = "mongo opts must be a table";
        return false;
    }
    sol::table tbl = obj.as<sol::table>();

    auto read_bool = [&](const char* key, bool& out) -> bool {
        sol::object o = tbl.get<sol::object>(key);
        if (o == sol::lua_nil)
            return true;
        if (o.get_type() != sol::type::boolean)
        {
            err = std::string("mongo opts.") + key + " must be boolean";
            return false;
        }
        out = o.as<bool>();
        return true;
    };
    if (!read_bool("upsert", opts.upsert) || !read_bool("return_after", opts.return_after))
        return false;

    sol::object rd = tbl.get<sol::object>("return_document");
    if (rd != sol::lua_nil)
    {
        if (rd.get_type() == sol::type::boolean)
        {
            opts.return_after = rd.as<bool>();
        }
        else if (rd.get_type() == sol::type::string)
        {
            const std::string v = rd.as<std::string>();
            if (v == "after" || v == "new")
                opts.return_after = true;
            else if (v == "before" || v == "old")
                opts.return_after = false;
            else
            {
                err = "mongo opts.return_document must be 'before' or 'after'";
                return false;
            }
        }
        else
        {
            err = "mongo opts.return_document must be string or boolean";
            return false;
        }
    }

    lua_State* L = tbl.lua_state();
    auto read_doc = [&](const char* key, std::optional<bsoncxx::document::value>& out) -> bool {
        sol::object o = tbl.get<sol::object>(key);
        if (o == sol::lua_nil)
            return true;
        if (o.get_type() != sol::type::table)
        {
            err = std::string("mongo opts.") + key + " must be a table";
            return false;
        }
        sol::stack::push(L, o);
        const int idx = lua_gettop(L);
        bool ok = LuaToBsonDocument(L, idx, out, err);
        lua_pop(L, 1);
        if (!ok)
            err = std::string("mongo opts.") + key + ": " + err;
        return ok;
    };
    return read_doc("sort", opts.sort) && read_doc("projection", opts.projection);
}

/// 解析批量写操作数组：
///   { { op = "insertOne", doc = {...} },
///     { op = "updateOne", filter = {...}, update = {...} | pipeline = {...}, upsert = true },
///     { op = "updateMany", ... },
///     { op = "replaceOne", filter = {...}, doc = {...}, upsert = true },
///     { op = "deleteOne", filter = {...} },
///     { op = "deleteMany", filter = {...} } }
bool ParseBulkOps(const sol::object& obj, std::vector<MongoBulkOp>& out, std::string& err)
{
    if (obj.get_type() != sol::type::table)
    {
        err = "operations must be a table";
        return false;
    }
    lua_State* L   = obj.lua_state();
    sol::table arr = obj.as<sol::table>();
    sol::stack::push(L, arr);
    const size_t len = lua_rawlen(L, -1);
    lua_pop(L, 1);
    if (len == 0)
    {
        err = "operations must be a non-empty array";
        return false;
    }

    auto to_doc = [&](const sol::object& o, const std::string& what,
                      std::optional<bsoncxx::document::value>& doc) -> bool {
        if (o.get_type() != sol::type::table)
        {
            err = what + " must be a table";
            return false;
        }
        sol::stack::push(L, o);
        std::string derr;
        bool ok = LuaToBsonDocument(L, lua_gettop(L), doc, derr);
        lua_pop(L, 1);
        if (!ok)
            err = what + ": " + derr;
        return ok;
    };

    auto read_upsert = [&](const sol::table& tbl, bool& upsert, const std::string& at) -> bool {
        sol::object u = tbl.get<sol::object>("upsert");
        if (u == sol::lua_nil)
            return true;
        if (u.get_type() != sol::type::boolean)
        {
            err = at + ".upsert must be boolean";
            return false;
        }
        upsert = u.as<bool>();
        return true;
    };

    for (size_t i = 1; i <= len; ++i)
    {
        const std::string at = "operations[" + std::to_string(i) + "]";
        sol::object item     = arr.get<sol::object>(static_cast<int>(i));
        if (item.get_type() != sol::type::table)
        {
            err = at + " must be a table";
            return false;
        }
        sol::table  op_tbl   = item.as<sol::table>();
        sol::object kind_obj = op_tbl.get<sol::object>("op");
        if (kind_obj.get_type() != sol::type::string)
        {
            err = at + ".op must be string";
            return false;
        }
        const std::string kind = kind_obj.as<std::string>();
        MongoBulkOp       op;
        if (kind == "insertOne")
        {
            op.kind            = MongoBulkOpKind::InsertOne;
            sol::object docobj = op_tbl.get<sol::object>("doc");
            if (docobj == sol::lua_nil)
                docobj = op_tbl.get<sol::object>("document");
            if (!to_doc(docobj, at + ".doc", op.doc))
                return false;
        }
        else if (kind == "updateOne" || kind == "updateMany")
        {
            op.kind = kind == "updateOne" ? MongoBulkOpKind::UpdateOne
                                          : MongoBulkOpKind::UpdateMany;
            if (!to_doc(op_tbl.get<sol::object>("filter"), at + ".filter", op.filter))
                return false;
            sol::object uobj = op_tbl.get<sol::object>("update");
            if (uobj == sol::lua_nil)
                uobj = op_tbl.get<sol::object>("pipeline");
            if (uobj.get_type() != sol::type::table)
            {
                err = at + ".update must be a table";
                return false;
            }
            sol::stack::push(L, uobj);
            const int   idx = lua_gettop(L);
            std::string derr;
            std::optional<bsoncxx::document::value> udoc;
            if (LuaToBsonDocument(L, idx, udoc, derr))
                op.update = std::move(udoc);
            else
            {
                std::optional<bsoncxx::array::value> upipe;
                if (!LuaToBsonArray(L, idx, upipe, derr))
                {
                    lua_pop(L, 1);
                    err = at + ".update: " + derr;
                    return false;
                }
                op.pipeline = std::move(upipe);
            }
            lua_pop(L, 1);
            if (!read_upsert(op_tbl, op.upsert, at))
                return false;
        }
        else if (kind == "replaceOne")
        {
            op.kind = MongoBulkOpKind::ReplaceOne;
            if (!to_doc(op_tbl.get<sol::object>("filter"), at + ".filter", op.filter))
                return false;
            sol::object docobj = op_tbl.get<sol::object>("doc");
            if (docobj == sol::lua_nil)
                docobj = op_tbl.get<sol::object>("replacement");
            if (!to_doc(docobj, at + ".doc", op.doc))
                return false;
            if (!read_upsert(op_tbl, op.upsert, at))
                return false;
        }
        else if (kind == "deleteOne" || kind == "deleteMany")
        {
            op.kind = kind == "deleteOne" ? MongoBulkOpKind::DeleteOne
                                          : MongoBulkOpKind::DeleteMany;
            if (!to_doc(op_tbl.get<sol::object>("filter"), at + ".filter", op.filter))
                return false;
        }
        else
        {
            err = at + ".op '" + kind +
                  "' is not supported (expected insertOne/updateOne/updateMany/replaceOne/"
                  "deleteOne/deleteMany)";
            return false;
        }
        out.push_back(std::move(op));
    }
    return true;
}

sol::table BulkResultToLua(lua_State* L, const MongoBulkResult& r)
{
    sol::table t  = sol::state_view(L).create_table();
    t["inserted"] = r.inserted;
    t["matched"]  = r.matched;
    t["modified"] = r.modified;
    t["deleted"]  = r.deleted;
    t["upserted"] = r.upserted;
    return t;
}

} // namespace

void register_mongodb(std::shared_ptr<Script>& scriptPtr)
{
    auto mongo = scriptPtr->create_table("mongo");
    auto* mgr  = gb::MongoManager::Instance();

    lua_State* L = mongo.lua_state();
    sol::table raw = sol::state_view(L).create_table();
    mongo["_raw"]  = raw;

    // ── 同步连接/状态（与 redis.Connect / pg.IsConnected 对齐）────────────────
    mongo["Connect"] = [](sol::table cfg) -> bool {
        MongoConfig c;
        std::string err;
        if (!ParseLuaConfig(cfg, c, err))
        {
            gb::log::Error(std::source_location::current(), "[MongoDB] mongo.Connect config invalid: {}", err);
            return false;
        }
        std::string init_err;
        if (!gb::MongoManager::Instance()->Init(c, init_err))
        {
            gb::log::Error(std::source_location::current(), "[MongoDB] mongo.Connect failed: {}", init_err);
            return false;
        }
        return true;
    };

    mongo["IsConnected"] = []() -> bool {
        return gb::MongoManager::Instance()->IsConnected();
    };

    /// 校验库名：返回 "" 表示合法，否则返回错误消息（供 Lua 层 Use / Db 使用）
    mongo["_check_db"] = [](const std::string& db) -> std::string {
        std::string err;
        if (!gb::ValidateDatabaseName(db, err))
            return err;
        return "";
    };

    // ── 异步原语（raw：显式 db 作首个参数）─────────────────────────────────
    // 约定：callback(err, result)，err="" 成功，回调在发起 Worker 线程执行。

    /// raw.AsyncPing(callback(err, ok)) — Ping 走 admin，不需要业务库
    mongo["AsyncPing"] = [mgr](sol::main_function cb) {
        auto w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w)
            return;
        auto bridge = LuaMongoBridge::Create(w, std::move(cb));
        mgr->AsyncPing([bridge](MongoStatus st) {
            bridge->PostAndInvoke([st = std::move(st)](sol::main_function& cb) {
                return cb(st.ok() ? "" : st.message, st.ok());
            });
        });
    };

    /// raw.AsyncInsertOne(db, coll, doc, callback(err, ok))
    raw["AsyncInsertOne"] = [mgr](const std::string& db, const std::string& coll,
                                  sol::this_state ts, sol::variadic_args va) {
        lua_State* L = ts;
        auto w       = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w)
            return;
        ArgReader a{L, va, {}};
        if (va.size() < 2 || !a.IsType(va.size() - 1, sol::type::function))
        {
            gb::log::Error(std::source_location::current(), "[MongoDB] AsyncInsertOne expects (coll, doc, callback)");
            return;
        }
        auto bridge = LuaMongoBridge::Create(w, a.CbAt(va.size() - 1));
        std::string derr;
        if (!CheckDbName(db, derr))
        {
            ReplyError(bridge, derr, false);
            return;
        }
        if (coll.empty())
        {
            ReplyError(bridge, "collection name is empty", false);
            return;
        }
        std::optional<bsoncxx::document::value> doc;
        if (!a.ToDoc(0, "doc", doc))
        {
            ReplyError(bridge, a.err, false);
            return;
        }
        mgr->AsyncInsertOne(db, coll, std::move(*doc), [bridge](MongoStatus st, bool ok) {
            bridge->PostAndInvoke([st = std::move(st), ok](sol::main_function& cb) {
                return cb(st.ok() ? "" : st.message, ok);
            });
        });
    };

    /// raw.AsyncInsertMany(db, coll, docs, [opts], callback(err, { inserted = n, ids = {...} }))
    /// docs 为文档数组；opts = { ordered = false }（默认 true）
    raw["AsyncInsertMany"] = [mgr](const std::string& db, const std::string& coll,
                                   sol::this_state ts, sol::variadic_args va) {
        lua_State* L = ts;
        auto w       = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w)
            return;
        ArgReader a{L, va, {}};
        const size_t n = va.size();
        if (n < 2 || !a.IsType(n - 1, sol::type::function))
        {
            gb::log::Error(std::source_location::current(), "[MongoDB] AsyncInsertMany expects (coll, docs, [opts], callback)");
            return;
        }
        auto bridge = LuaMongoBridge::Create(w, a.CbAt(n - 1));
        std::string derr;
        if (!CheckDbName(db, derr))
        {
            ReplyError(bridge, derr, sol::lua_nil);
            return;
        }
        if (coll.empty())
        {
            ReplyError(bridge, "collection name is empty", sol::lua_nil);
            return;
        }
        std::vector<bsoncxx::document::value> docs;
        if (!ParseDocList(a.ObjectAt(0), docs, a.err))
        {
            ReplyError(bridge, a.err, sol::lua_nil);
            return;
        }
        bool ordered = true;
        if (n >= 3)
        {
            std::string perr;
            if (!ParseInsertManyOpts(a.ObjectAt(1), ordered, perr))
            {
                ReplyError(bridge, perr, sol::lua_nil);
                return;
            }
        }
        mgr->AsyncInsertMany(
            db, coll, std::move(docs), ordered,
            [bridge](MongoStatus st, MongoInsertManyResult r) {
                bridge->PostAndInvoke(
                    [st = std::move(st), r = std::move(r)](sol::main_function& cb) {
                        if (!st.ok())
                            return cb(st.message, sol::lua_nil);
                        lua_State* L = cb.lua_state();
                        return cb("", InsertManyResultToLua(L, r));
                    });
            });
    };

    /// raw.AsyncFindOne(db, coll, filter, [opts], callback(err, doc))
    raw["AsyncFindOne"] = [mgr](const std::string& db, const std::string& coll,
                                sol::this_state ts, sol::variadic_args va) {
        lua_State* L = ts;
        auto w       = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w)
            return;
        ArgReader a{L, va, {}};
        const size_t n = va.size();
        if (n < 2 || !a.IsType(n - 1, sol::type::function))
        {
            gb::log::Error(std::source_location::current(), "[MongoDB] AsyncFindOne expects (coll, filter, [opts], callback)");
            return;
        }
        auto bridge = LuaMongoBridge::Create(w, a.CbAt(n - 1));
        std::string derr;
        if (!CheckDbName(db, derr))
        {
            ReplyError(bridge, derr, sol::lua_nil);
            return;
        }
        if (coll.empty())
        {
            ReplyError(bridge, "collection name is empty", sol::lua_nil);
            return;
        }
        std::optional<bsoncxx::document::value> filter;
        if (!a.ToDoc(0, "filter", filter))
        {
            ReplyError(bridge, a.err, sol::lua_nil);
            return;
        }
        MongoFindOptions opts;
        if (n >= 3)
        {
            sol::object o = a.ObjectAt(1);
            if (o.get_type() != sol::type::table)
            {
                ReplyError(bridge, "opts must be a table", sol::lua_nil);
                return;
            }
            std::string perr;
            if (!ParseFindOptions(o.as<sol::table>(), opts, perr))
            {
                ReplyError(bridge, perr, sol::lua_nil);
                return;
            }
        }
        mgr->AsyncFindOne(db, coll, std::move(*filter), std::move(opts),
                          [bridge](MongoStatus st, std::optional<bsoncxx::document::value> doc) {
                              bridge->PostAndInvoke(
                                  [st = std::move(st), doc = std::move(doc)](sol::main_function& cb) {
                                      lua_State* L = cb.lua_state();
                                      if (!st.ok())
                                          return cb(st.message, sol::lua_nil);
                                      if (!doc)
                                          return cb("", sol::lua_nil);
                                      return cb("", BsonDocumentToLua(L, doc->view()));
                                  });
                          });
    };

    /// raw.AsyncFind(db, coll, filter, [opts], callback(err, docs))
    raw["AsyncFind"] = [mgr](const std::string& db, const std::string& coll,
                             sol::this_state ts, sol::variadic_args va) {
        lua_State* L = ts;
        auto w       = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w)
            return;
        ArgReader a{L, va, {}};
        const size_t n = va.size();
        if (n < 2 || !a.IsType(n - 1, sol::type::function))
        {
            gb::log::Error(std::source_location::current(), "[MongoDB] AsyncFind expects (coll, filter, [opts], callback)");
            return;
        }
        auto bridge = LuaMongoBridge::Create(w, a.CbAt(n - 1));
        std::string derr;
        if (!CheckDbName(db, derr))
        {
            ReplyError(bridge, derr, sol::lua_nil);
            return;
        }
        if (coll.empty())
        {
            ReplyError(bridge, "collection name is empty", sol::lua_nil);
            return;
        }
        std::optional<bsoncxx::document::value> filter;
        if (!a.ToDoc(0, "filter", filter))
        {
            ReplyError(bridge, a.err, sol::lua_nil);
            return;
        }
        MongoFindOptions opts;
        if (n >= 3)
        {
            sol::object o = a.ObjectAt(1);
            if (o.get_type() != sol::type::table)
            {
                ReplyError(bridge, "opts must be a table", sol::lua_nil);
                return;
            }
            std::string perr;
            if (!ParseFindOptions(o.as<sol::table>(), opts, perr))
            {
                ReplyError(bridge, perr, sol::lua_nil);
                return;
            }
        }
        mgr->AsyncFind(
            db, coll, std::move(*filter), std::move(opts),
            [bridge](MongoStatus st, std::vector<bsoncxx::document::value> docs) {
                bridge->PostAndInvoke(
                    [st = std::move(st), docs = std::move(docs)](sol::main_function& cb) {
                        lua_State* L = cb.lua_state();
                        if (!st.ok())
                            return cb(st.message, sol::lua_nil);
                        sol::table out = sol::state_view(L).create_table();
                        size_t i       = 1;
                        for (const auto& d : docs)
                            out[i++] = BsonDocumentToLua(L, d.view());
                        return cb("", std::move(out));
                    });
            });
    };

    /// raw.AsyncAggregate(db, coll, pipeline, [opts], callback(err, docs))
    /// pipeline 为阶段数组：[ { ["$match"] = {...} }, { ["$group"] = {...} } ]
    /// opts = { allow_disk_use = true, batch_size = 1000 }
    raw["AsyncAggregate"] = [mgr](const std::string& db, const std::string& coll,
                                  sol::this_state ts, sol::variadic_args va) {
        lua_State* L = ts;
        auto w       = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w)
            return;
        ArgReader a{L, va, {}};
        const size_t n = va.size();
        if (n < 2 || !a.IsType(n - 1, sol::type::function))
        {
            gb::log::Error(std::source_location::current(), "[MongoDB] AsyncAggregate expects (coll, pipeline, [opts], callback)");
            return;
        }
        auto bridge = LuaMongoBridge::Create(w, a.CbAt(n - 1));
        std::string derr;
        if (!CheckDbName(db, derr))
        {
            ReplyError(bridge, derr, sol::lua_nil);
            return;
        }
        if (coll.empty())
        {
            ReplyError(bridge, "collection name is empty", sol::lua_nil);
            return;
        }
        std::optional<bsoncxx::array::value> pipeline;
        if (!a.ToArray(0, "pipeline", pipeline))
        {
            ReplyError(bridge, a.err, sol::lua_nil);
            return;
        }
        MongoAggregateOptions opts;
        if (n >= 3)
        {
            std::string perr;
            if (!ParseAggregateOpts(a.ObjectAt(1), opts, perr))
            {
                ReplyError(bridge, perr, sol::lua_nil);
                return;
            }
        }
        mgr->AsyncAggregate(
            db, coll, std::move(*pipeline), opts,
            [bridge](MongoStatus st, std::vector<bsoncxx::document::value> docs) {
                bridge->PostAndInvoke(
                    [st = std::move(st), docs = std::move(docs)](sol::main_function& cb) {
                        lua_State* L = cb.lua_state();
                        if (!st.ok())
                            return cb(st.message, sol::lua_nil);
                        sol::table out = sol::state_view(L).create_table();
                        size_t i       = 1;
                        for (const auto& d : docs)
                            out[i++] = BsonDocumentToLua(L, d.view());
                        return cb("", std::move(out));
                    });
            });
    };

    /// raw.AsyncCount(db, coll, filter, callback(err, n))
    raw["AsyncCount"] = [mgr](const std::string& db, const std::string& coll,
                              sol::this_state ts, sol::variadic_args va) {
        lua_State* L = ts;
        auto w       = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w)
            return;
        ArgReader a{L, va, {}};
        const size_t n = va.size();
        if (n < 2 || !a.IsType(n - 1, sol::type::function))
        {
            gb::log::Error(std::source_location::current(), "[MongoDB] AsyncCount expects (coll, filter, callback)");
            return;
        }
        auto bridge = LuaMongoBridge::Create(w, a.CbAt(n - 1));
        std::string derr;
        if (!CheckDbName(db, derr))
        {
            ReplyError(bridge, derr, 0);
            return;
        }
        if (coll.empty())
        {
            ReplyError(bridge, "collection name is empty", 0);
            return;
        }
        std::optional<bsoncxx::document::value> filter;
        if (!a.ToDoc(0, "filter", filter))
        {
            ReplyError(bridge, a.err, 0);
            return;
        }
        mgr->AsyncCount(db, coll, std::move(*filter), [bridge](MongoStatus st, int64_t count) {
            bridge->PostAndInvoke([st = std::move(st), count](sol::main_function& cb) {
                return cb(st.ok() ? "" : st.message, count);
            });
        });
    };

    /// raw.AsyncUpdateOne(db, coll, filter, update, [opts], callback(err, res))
    /// opts = { upsert = true }；未传时为 upsert=false
    raw["AsyncUpdateOne"] = [mgr](const std::string& db, const std::string& coll,
                                  sol::this_state ts, sol::variadic_args va) {
        lua_State* L = ts;
        auto w       = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w)
            return;
        ArgReader a{L, va, {}};
        const size_t n = va.size();
        if (n < 3 || !a.IsType(n - 1, sol::type::function))
        {
            gb::log::Error(std::source_location::current(), "[MongoDB] AsyncUpdateOne expects (coll, filter, update, [opts], callback)");
            return;
        }
        auto bridge = LuaMongoBridge::Create(w, a.CbAt(n - 1));
        std::string derr;
        if (!CheckDbName(db, derr))
        {
            ReplyError(bridge, derr, sol::lua_nil);
            return;
        }
        if (coll.empty())
        {
            ReplyError(bridge, "collection name is empty", sol::lua_nil);
            return;
        }
        std::optional<bsoncxx::document::value> filter, update_doc;
        std::optional<bsoncxx::array::value>    update_pipeline;
        if (!a.ToDoc(0, "filter", filter) || !a.ToUpdate(1, update_doc, update_pipeline))
        {
            ReplyError(bridge, a.err, sol::lua_nil);
            return;
        }
        bool upsert = false;
        if (n >= 4)
        {
            std::string perr;
            if (!ParseUpsertOpts(a.ObjectAt(2), upsert, perr))
            {
                ReplyError(bridge, perr, sol::lua_nil);
                return;
            }
        }
        auto on_result = [bridge](MongoStatus st, MongoUpdateResult r) {
            bridge->PostAndInvoke([st = std::move(st), r](sol::main_function& cb) {
                if (!st.ok())
                    return cb(st.message, sol::lua_nil);
                lua_State* L = cb.lua_state();
                return cb("", UpdateResultToLua(L, r));
            });
        };
        if (update_pipeline)
            mgr->AsyncUpdateOnePipeline(db, coll, std::move(*filter), std::move(*update_pipeline),
                                        upsert, std::move(on_result));
        else
            mgr->AsyncUpdateOne(db, coll, std::move(*filter), std::move(*update_doc), upsert,
                                std::move(on_result));
    };

    /// raw.AsyncUpdateMany(db, coll, filter, update, [opts], callback(err, res))
    raw["AsyncUpdateMany"] = [mgr](const std::string& db, const std::string& coll,
                                   sol::this_state ts, sol::variadic_args va) {
        lua_State* L = ts;
        auto w       = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w)
            return;
        ArgReader a{L, va, {}};
        const size_t n = va.size();
        if (n < 3 || !a.IsType(n - 1, sol::type::function))
        {
            gb::log::Error(std::source_location::current(), "[MongoDB] AsyncUpdateMany expects (coll, filter, update, [opts], callback)");
            return;
        }
        auto bridge = LuaMongoBridge::Create(w, a.CbAt(n - 1));
        std::string derr;
        if (!CheckDbName(db, derr))
        {
            ReplyError(bridge, derr, sol::lua_nil);
            return;
        }
        if (coll.empty())
        {
            ReplyError(bridge, "collection name is empty", sol::lua_nil);
            return;
        }
        std::optional<bsoncxx::document::value> filter, update_doc;
        std::optional<bsoncxx::array::value>    update_pipeline;
        if (!a.ToDoc(0, "filter", filter) || !a.ToUpdate(1, update_doc, update_pipeline))
        {
            ReplyError(bridge, a.err, sol::lua_nil);
            return;
        }
        bool upsert = false;
        if (n >= 4)
        {
            std::string perr;
            if (!ParseUpsertOpts(a.ObjectAt(2), upsert, perr))
            {
                ReplyError(bridge, perr, sol::lua_nil);
                return;
            }
        }
        auto on_result = [bridge](MongoStatus st, MongoUpdateResult r) {
            bridge->PostAndInvoke([st = std::move(st), r](sol::main_function& cb) {
                if (!st.ok())
                    return cb(st.message, sol::lua_nil);
                lua_State* L = cb.lua_state();
                return cb("", UpdateResultToLua(L, r));
            });
        };
        if (update_pipeline)
            mgr->AsyncUpdateManyPipeline(db, coll, std::move(*filter), std::move(*update_pipeline),
                                         upsert, std::move(on_result));
        else
            mgr->AsyncUpdateMany(db, coll, std::move(*filter), std::move(*update_doc), upsert,
                                 std::move(on_result));
    };

    /// raw.AsyncReplaceOne(db, coll, filter, replacement, [opts], callback(err, res))
    raw["AsyncReplaceOne"] = [mgr](const std::string& db, const std::string& coll,
                                   sol::this_state ts, sol::variadic_args va) {
        lua_State* L = ts;
        auto w       = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w)
            return;
        ArgReader a{L, va, {}};
        const size_t n = va.size();
        if (n < 3 || !a.IsType(n - 1, sol::type::function))
        {
            gb::log::Error(std::source_location::current(), 
                "[MongoDB] AsyncReplaceOne expects (coll, filter, replacement, [opts], callback)");
            return;
        }
        auto bridge = LuaMongoBridge::Create(w, a.CbAt(n - 1));
        std::string derr;
        if (!CheckDbName(db, derr))
        {
            ReplyError(bridge, derr, sol::lua_nil);
            return;
        }
        if (coll.empty())
        {
            ReplyError(bridge, "collection name is empty", sol::lua_nil);
            return;
        }
        std::optional<bsoncxx::document::value> filter, replacement;
        if (!a.ToDoc(0, "filter", filter) || !a.ToDoc(1, "replacement", replacement))
        {
            ReplyError(bridge, a.err, sol::lua_nil);
            return;
        }
        bool upsert = false;
        if (n >= 4)
        {
            std::string perr;
            if (!ParseUpsertOpts(a.ObjectAt(2), upsert, perr))
            {
                ReplyError(bridge, perr, sol::lua_nil);
                return;
            }
        }
        mgr->AsyncReplaceOne(
            db, coll, std::move(*filter), std::move(*replacement), upsert,
            [bridge](MongoStatus st, MongoUpdateResult r) {
                bridge->PostAndInvoke([st = std::move(st), r](sol::main_function& cb) {
                    if (!st.ok())
                        return cb(st.message, sol::lua_nil);
                    lua_State* L = cb.lua_state();
                    return cb("", UpdateResultToLua(L, r));
                });
            });
    };

    /// raw.AsyncUpsert(db, coll, filter, update, callback(err, res))
    raw["AsyncUpsert"] = [mgr](const std::string& db, const std::string& coll,
                               sol::this_state ts, sol::variadic_args va) {
        lua_State* L = ts;
        auto w       = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w)
            return;
        ArgReader a{L, va, {}};
        const size_t n = va.size();
        if (n < 3 || !a.IsType(n - 1, sol::type::function))
        {
            gb::log::Error(std::source_location::current(), "[MongoDB] AsyncUpsert expects (coll, filter, update, callback)");
            return;
        }
        auto bridge = LuaMongoBridge::Create(w, a.CbAt(n - 1));
        std::string derr;
        if (!CheckDbName(db, derr))
        {
            ReplyError(bridge, derr, sol::lua_nil);
            return;
        }
        if (coll.empty())
        {
            ReplyError(bridge, "collection name is empty", sol::lua_nil);
            return;
        }
        std::optional<bsoncxx::document::value> filter, update;
        if (!a.ToDoc(0, "filter", filter) || !a.ToDoc(1, "update", update))
        {
            ReplyError(bridge, a.err, sol::lua_nil);
            return;
        }
        mgr->AsyncUpsert(
            db, coll, std::move(*filter), std::move(*update),
            [bridge](MongoStatus st, MongoUpdateResult r) {
                bridge->PostAndInvoke([st = std::move(st), r](sol::main_function& cb) {
                    if (!st.ok())
                        return cb(st.message, sol::lua_nil);
                    lua_State* L = cb.lua_state();
                    return cb("", UpdateResultToLua(L, r));
                });
            });
    };

    /// raw.AsyncDeleteOne(db, coll, filter, callback(err, n))
    raw["AsyncDeleteOne"] = [mgr](const std::string& db, const std::string& coll,
                                  sol::this_state ts, sol::variadic_args va) {
        lua_State* L = ts;
        auto w       = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w)
            return;
        ArgReader a{L, va, {}};
        const size_t n = va.size();
        if (n < 2 || !a.IsType(n - 1, sol::type::function))
        {
            gb::log::Error(std::source_location::current(), "[MongoDB] AsyncDeleteOne expects (coll, filter, callback)");
            return;
        }
        auto bridge = LuaMongoBridge::Create(w, a.CbAt(n - 1));
        std::string derr;
        if (!CheckDbName(db, derr))
        {
            ReplyError(bridge, derr, 0);
            return;
        }
        if (coll.empty())
        {
            ReplyError(bridge, "collection name is empty", 0);
            return;
        }
        std::optional<bsoncxx::document::value> filter;
        if (!a.ToDoc(0, "filter", filter))
        {
            ReplyError(bridge, a.err, 0);
            return;
        }
        mgr->AsyncDeleteOne(db, coll, std::move(*filter), [bridge](MongoStatus st, int64_t count) {
            bridge->PostAndInvoke([st = std::move(st), count](sol::main_function& cb) {
                return cb(st.ok() ? "" : st.message, count);
            });
        });
    };

    /// raw.AsyncDeleteMany(db, coll, filter, callback(err, n))
    raw["AsyncDeleteMany"] = [mgr](const std::string& db, const std::string& coll,
                                   sol::this_state ts, sol::variadic_args va) {
        lua_State* L = ts;
        auto w       = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w)
            return;
        ArgReader a{L, va, {}};
        const size_t n = va.size();
        if (n < 2 || !a.IsType(n - 1, sol::type::function))
        {
            gb::log::Error(std::source_location::current(), "[MongoDB] AsyncDeleteMany expects (coll, filter, callback)");
            return;
        }
        auto bridge = LuaMongoBridge::Create(w, a.CbAt(n - 1));
        std::string derr;
        if (!CheckDbName(db, derr))
        {
            ReplyError(bridge, derr, 0);
            return;
        }
        if (coll.empty())
        {
            ReplyError(bridge, "collection name is empty", 0);
            return;
        }
        std::optional<bsoncxx::document::value> filter;
        if (!a.ToDoc(0, "filter", filter))
        {
            ReplyError(bridge, a.err, 0);
            return;
        }
        mgr->AsyncDeleteMany(db, coll, std::move(*filter), [bridge](MongoStatus st, int64_t count) {
            bridge->PostAndInvoke([st = std::move(st), count](sol::main_function& cb) {
                return cb(st.ok() ? "" : st.message, count);
            });
        });
    };

    /// raw.AsyncRunCommand(db, cmd, callback(err, result))
    raw["AsyncRunCommand"] = [mgr](const std::string& db, sol::this_state ts,
                                   sol::variadic_args va) {
        lua_State* L = ts;
        auto w       = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w)
            return;
        ArgReader a{L, va, {}};
        const size_t n = va.size();
        if (n < 2 || !a.IsType(n - 1, sol::type::function))
        {
            gb::log::Error(std::source_location::current(), "[MongoDB] AsyncRunCommand expects (cmd, callback)");
            return;
        }
        auto bridge = LuaMongoBridge::Create(w, a.CbAt(n - 1));
        std::string derr;
        if (!CheckDbName(db, derr))
        {
            ReplyError(bridge, derr, sol::lua_nil);
            return;
        }
        std::optional<bsoncxx::document::value> cmd;
        if (!a.ToDoc(0, "command", cmd))
        {
            ReplyError(bridge, a.err, sol::lua_nil);
            return;
        }
        mgr->AsyncRunCommand(
            db, std::move(*cmd),
            [bridge](MongoStatus st, std::optional<bsoncxx::document::value> doc) {
                bridge->PostAndInvoke(
                    [st = std::move(st), doc = std::move(doc)](
                        sol::main_function& cb) {
                        lua_State* L = cb.lua_state();
                        if (!st.ok())
                            return cb(st.message, sol::lua_nil);
                        if (!doc)
                            return cb("", sol::lua_nil);
                        return cb("", BsonDocumentToLua(L, doc->view()));
                    });
            });
    };

    // ── 索引与集合管理 ─────────────────────────────────────────────────────

    /// raw.AsyncCreateIndex(db, coll, keys, [opts], callback(err, ok))
    /// keys = { player_id = 1 }；opts = { name = "...", unique = true, sparse = true }
    raw["AsyncCreateIndex"] = [mgr](const std::string& db, const std::string& coll,
                                    sol::this_state ts, sol::variadic_args va) {
        lua_State* L = ts;
        auto w       = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w)
            return;
        ArgReader a{L, va, {}};
        const size_t n = va.size();
        if (n < 2 || !a.IsType(n - 1, sol::type::function))
        {
            gb::log::Error(std::source_location::current(), "[MongoDB] AsyncCreateIndex expects (coll, keys, [opts], callback)");
            return;
        }
        auto bridge = LuaMongoBridge::Create(w, a.CbAt(n - 1));
        std::string derr;
        if (!CheckDbName(db, derr))
        {
            ReplyError(bridge, derr, false);
            return;
        }
        if (coll.empty())
        {
            ReplyError(bridge, "collection name is empty", false);
            return;
        }
        std::optional<bsoncxx::document::value> keys;
        if (!a.ToDoc(0, "keys", keys))
        {
            ReplyError(bridge, a.err, false);
            return;
        }
        std::string iname;
        bool        unique = false, sparse = false;
        if (n >= 3)
        {
            sol::object o = a.ObjectAt(1);
            if (o.get_type() != sol::type::table)
            {
                ReplyError(bridge, "opts must be a table", false);
                return;
            }
            std::string perr;
            if (!ParseIndexOptions(o.as<sol::table>(), iname, unique, sparse, perr))
            {
                ReplyError(bridge, perr, false);
                return;
            }
        }
        MongoIndexSpec spec(std::move(*keys), std::move(iname), unique, sparse);
        mgr->AsyncCreateIndex(
            db, coll, std::move(spec),
            [bridge](MongoStatus st) {
                bridge->PostAndInvoke([st = std::move(st)](sol::main_function& cb) {
                    const bool ok = st.ok();
                    return cb(ok ? "" : st.message, ok);
                });
            });
    };

    /// raw.AsyncCreateIndexes(db, coll, specs, callback(err, ok))
    /// specs = { { keys = { a = 1 }, name = "idx_a", unique = true }, ... }
    raw["AsyncCreateIndexes"] = [mgr](const std::string& db, const std::string& coll,
                                      sol::this_state ts, sol::variadic_args va) {
        lua_State* L = ts;
        auto w       = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w)
            return;
        ArgReader a{L, va, {}};
        const size_t n = va.size();
        if (n < 2 || !a.IsType(n - 1, sol::type::function))
        {
            gb::log::Error(std::source_location::current(), "[MongoDB] AsyncCreateIndexes expects (coll, specs, callback)");
            return;
        }
        auto bridge = LuaMongoBridge::Create(w, a.CbAt(n - 1));
        std::string derr;
        if (!CheckDbName(db, derr))
        {
            ReplyError(bridge, derr, false);
            return;
        }
        if (coll.empty())
        {
            ReplyError(bridge, "collection name is empty", false);
            return;
        }
        std::vector<MongoIndexSpec> specs;
        if (!ParseIndexSpecList(a.ObjectAt(0), specs, a.err))
        {
            ReplyError(bridge, a.err, false);
            return;
        }
        mgr->AsyncCreateIndexes(
            db, coll, std::move(specs),
            [bridge](MongoStatus st) {
                bridge->PostAndInvoke([st = std::move(st)](sol::main_function& cb) {
                    const bool ok = st.ok();
                    return cb(ok ? "" : st.message, ok);
                });
            });
    };

    /// raw.AsyncDropIndex(db, coll, name, callback(err, ok))
    raw["AsyncDropIndex"] = [mgr](const std::string& db, const std::string& coll,
                                  sol::this_state ts, sol::variadic_args va) {
        lua_State* L = ts;
        auto w       = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w)
            return;
        ArgReader a{L, va, {}};
        const size_t n = va.size();
        if (n < 2 || !a.IsType(n - 1, sol::type::function))
        {
            gb::log::Error(std::source_location::current(), "[MongoDB] AsyncDropIndex expects (coll, name, callback)");
            return;
        }
        auto bridge = LuaMongoBridge::Create(w, a.CbAt(n - 1));
        std::string derr;
        if (!CheckDbName(db, derr))
        {
            ReplyError(bridge, derr, false);
            return;
        }
        if (coll.empty())
        {
            ReplyError(bridge, "collection name is empty", false);
            return;
        }
        if (!a.IsType(0, sol::type::string))
        {
            ReplyError(bridge, "index name must be string", false);
            return;
        }
        std::string name = a.ObjectAt(0).as<std::string>();
        mgr->AsyncDropIndex(
            db, coll, name,
            [bridge](MongoStatus st) {
                bridge->PostAndInvoke([st = std::move(st)](sol::main_function& cb) {
                    const bool ok = st.ok();
                    return cb(ok ? "" : st.message, ok);
                });
            });
    };

    /// raw.AsyncListIndexes(db, coll, callback(err, docs))
    raw["AsyncListIndexes"] = [mgr](const std::string& db, const std::string& coll,
                                    sol::this_state ts, sol::variadic_args va) {
        lua_State* L = ts;
        auto w       = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w)
            return;
        ArgReader a{L, va, {}};
        const size_t n = va.size();
        if (n < 1 || !a.IsType(n - 1, sol::type::function))
        {
            gb::log::Error(std::source_location::current(), "[MongoDB] AsyncListIndexes expects (coll, callback)");
            return;
        }
        auto bridge = LuaMongoBridge::Create(w, a.CbAt(n - 1));
        std::string derr;
        if (!CheckDbName(db, derr))
        {
            ReplyError(bridge, derr, sol::lua_nil);
            return;
        }
        if (coll.empty())
        {
            ReplyError(bridge, "collection name is empty", sol::lua_nil);
            return;
        }
        mgr->AsyncListIndexes(
            db, coll,
            [bridge](MongoStatus st, std::vector<bsoncxx::document::value> docs) {
                bridge->PostAndInvoke(
                    [st = std::move(st), docs = std::move(docs)](sol::main_function& cb) {
                        lua_State* L = cb.lua_state();
                        if (!st.ok())
                            return cb(st.message, sol::lua_nil);
                        sol::table out = sol::state_view(L).create_table();
                        size_t i       = 1;
                        for (const auto& d : docs)
                            out[i++] = BsonDocumentToLua(L, d.view());
                        return cb("", std::move(out));
                    });
            });
    };

    /// raw.AsyncDropCollection(db, coll, callback(err, ok))
    raw["AsyncDropCollection"] = [mgr](const std::string& db, const std::string& coll,
                                       sol::this_state ts, sol::variadic_args va) {
        lua_State* L = ts;
        auto w       = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w)
            return;
        ArgReader a{L, va, {}};
        const size_t n = va.size();
        if (n < 1 || !a.IsType(n - 1, sol::type::function))
        {
            gb::log::Error(std::source_location::current(), "[MongoDB] AsyncDropCollection expects (coll, callback)");
            return;
        }
        auto bridge = LuaMongoBridge::Create(w, a.CbAt(n - 1));
        std::string derr;
        if (!CheckDbName(db, derr))
        {
            ReplyError(bridge, derr, false);
            return;
        }
        if (coll.empty())
        {
            ReplyError(bridge, "collection name is empty", false);
            return;
        }
        mgr->AsyncDropCollection(
            db, coll,
            [bridge](MongoStatus st) {
                bridge->PostAndInvoke([st = std::move(st)](sol::main_function& cb) {
                    const bool ok = st.ok();
                    return cb(ok ? "" : st.message, ok);
                });
            });
    };

    // ── 批量写与原子读改 ────────────────────────────────────────────────────

    /// raw.AsyncBulkWrite(db, coll, operations, [opts], callback(err, res))
    /// opts = { ordered = true }（默认 true）；res = { inserted, matched, modified, deleted, upserted }
    raw["AsyncBulkWrite"] = [mgr](const std::string& db, const std::string& coll,
                                  sol::this_state ts, sol::variadic_args va) {
        lua_State* L = ts;
        auto w       = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w)
            return;
        ArgReader a{L, va, {}};
        const size_t n = va.size();
        if (n < 2 || !a.IsType(n - 1, sol::type::function))
        {
            gb::log::Error(std::source_location::current(), "[MongoDB] AsyncBulkWrite expects (coll, operations, [opts], callback)");
            return;
        }
        auto bridge = LuaMongoBridge::Create(w, a.CbAt(n - 1));
        std::string derr;
        if (!CheckDbName(db, derr))
        {
            ReplyError(bridge, derr, sol::lua_nil);
            return;
        }
        if (coll.empty())
        {
            ReplyError(bridge, "collection name is empty", sol::lua_nil);
            return;
        }
        std::vector<MongoBulkOp> ops;
        if (!ParseBulkOps(a.ObjectAt(0), ops, a.err))
        {
            ReplyError(bridge, a.err, sol::lua_nil);
            return;
        }
        bool ordered = true;
        if (n >= 3)
        {
            std::string perr;
            if (!ParseInsertManyOpts(a.ObjectAt(1), ordered, perr))
            {
                ReplyError(bridge, perr, sol::lua_nil);
                return;
            }
        }
        mgr->AsyncBulkWrite(db, coll, std::move(ops), ordered,
                            [bridge](MongoStatus st, MongoBulkResult r) {
                                bridge->PostAndInvoke(
                                    [st = std::move(st), r](sol::main_function& cb) {
                                        lua_State* L = cb.lua_state();
                                        if (!st.ok())
                                            return cb(st.message, sol::lua_nil);
                                        return cb("", BulkResultToLua(L, r));
                                    });
                            });
    };

    /// raw.AsyncFindOneAndUpdate(db, coll, filter, update, [opts], callback(err, doc))
    /// update 传文档走普通更新，传数组走 pipeline；opts 见 ParseModifyOpts
    raw["AsyncFindOneAndUpdate"] = [mgr](const std::string& db, const std::string& coll,
                                         sol::this_state ts, sol::variadic_args va) {
        lua_State* L = ts;
        auto w       = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w)
            return;
        ArgReader a{L, va, {}};
        const size_t n = va.size();
        if (n < 3 || !a.IsType(n - 1, sol::type::function))
        {
            gb::log::Error(std::source_location::current(), 
                "[MongoDB] AsyncFindOneAndUpdate expects (coll, filter, update, [opts], callback)");
            return;
        }
        auto bridge = LuaMongoBridge::Create(w, a.CbAt(n - 1));
        std::string derr;
        if (!CheckDbName(db, derr))
        {
            ReplyError(bridge, derr, sol::lua_nil);
            return;
        }
        if (coll.empty())
        {
            ReplyError(bridge, "collection name is empty", sol::lua_nil);
            return;
        }
        std::optional<bsoncxx::document::value> filter, update_doc;
        std::optional<bsoncxx::array::value>    update_pipeline;
        if (!a.ToDoc(0, "filter", filter) || !a.ToUpdate(1, update_doc, update_pipeline))
        {
            ReplyError(bridge, a.err, sol::lua_nil);
            return;
        }
        MongoFindOneAndModifyOptions opts;
        if (n >= 4)
        {
            std::string perr;
            if (!ParseModifyOpts(a.ObjectAt(2), opts, perr))
            {
                ReplyError(bridge, perr, sol::lua_nil);
                return;
            }
        }
        auto on_result = MakeDocReply(bridge);
        if (update_pipeline)
            mgr->AsyncFindOneAndUpdatePipeline(db, coll, std::move(*filter),
                                               std::move(*update_pipeline), std::move(opts),
                                               std::move(on_result));
        else
            mgr->AsyncFindOneAndUpdate(db, coll, std::move(*filter), std::move(*update_doc),
                                       std::move(opts), std::move(on_result));
    };

    /// raw.AsyncFindOneAndReplace(db, coll, filter, replacement, [opts], callback(err, doc))
    raw["AsyncFindOneAndReplace"] = [mgr](const std::string& db, const std::string& coll,
                                          sol::this_state ts, sol::variadic_args va) {
        lua_State* L = ts;
        auto w       = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w)
            return;
        ArgReader a{L, va, {}};
        const size_t n = va.size();
        if (n < 3 || !a.IsType(n - 1, sol::type::function))
        {
            gb::log::Error(std::source_location::current(), "[MongoDB] AsyncFindOneAndReplace expects (coll, filter, replacement, "
                      "[opts], callback)");
            return;
        }
        auto bridge = LuaMongoBridge::Create(w, a.CbAt(n - 1));
        std::string derr;
        if (!CheckDbName(db, derr))
        {
            ReplyError(bridge, derr, sol::lua_nil);
            return;
        }
        if (coll.empty())
        {
            ReplyError(bridge, "collection name is empty", sol::lua_nil);
            return;
        }
        std::optional<bsoncxx::document::value> filter, replacement;
        if (!a.ToDoc(0, "filter", filter) || !a.ToDoc(1, "replacement", replacement))
        {
            ReplyError(bridge, a.err, sol::lua_nil);
            return;
        }
        MongoFindOneAndModifyOptions opts;
        if (n >= 4)
        {
            std::string perr;
            if (!ParseModifyOpts(a.ObjectAt(2), opts, perr))
            {
                ReplyError(bridge, perr, sol::lua_nil);
                return;
            }
        }
        mgr->AsyncFindOneAndReplace(db, coll, std::move(*filter), std::move(*replacement),
                                    std::move(opts), MakeDocReply(bridge));
    };

    /// raw.AsyncFindOneAndDelete(db, coll, filter, [opts], callback(err, doc))
    raw["AsyncFindOneAndDelete"] = [mgr](const std::string& db, const std::string& coll,
                                         sol::this_state ts, sol::variadic_args va) {
        lua_State* L = ts;
        auto w       = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w)
            return;
        ArgReader a{L, va, {}};
        const size_t n = va.size();
        if (n < 2 || !a.IsType(n - 1, sol::type::function))
        {
            gb::log::Error(std::source_location::current(), "[MongoDB] AsyncFindOneAndDelete expects (coll, filter, [opts], callback)");
            return;
        }
        auto bridge = LuaMongoBridge::Create(w, a.CbAt(n - 1));
        std::string derr;
        if (!CheckDbName(db, derr))
        {
            ReplyError(bridge, derr, sol::lua_nil);
            return;
        }
        if (coll.empty())
        {
            ReplyError(bridge, "collection name is empty", sol::lua_nil);
            return;
        }
        std::optional<bsoncxx::document::value> filter;
        if (!a.ToDoc(0, "filter", filter))
        {
            ReplyError(bridge, a.err, sol::lua_nil);
            return;
        }
        MongoFindOneAndModifyOptions opts;
        if (n >= 3)
        {
            std::string perr;
            if (!ParseModifyOpts(a.ObjectAt(1), opts, perr))
            {
                ReplyError(bridge, perr, sol::lua_nil);
                return;
            }
        }
        mgr->AsyncFindOneAndDelete(db, coll, std::move(*filter), std::move(opts),
                                   MakeDocReply(bridge));
    };

    // ── Lua 包装：当前库状态、Use/Database/Db 句柄、Await 协程桥 ────────────
    // 当前库存在该 Worker 自己的 Lua 状态里（mongo._current_db），不同 Worker 互不影响。
    if (luaL_dostring(L, R"(
        if not mongo._wrapped then
            mongo._current_db = nil
            local raw = mongo._raw
            local methods = {
                "AsyncInsertOne", "AsyncInsertMany", "AsyncFindOne", "AsyncFind",
                "AsyncAggregate", "AsyncCount",
                "AsyncUpdateOne", "AsyncUpdateMany", "AsyncReplaceOne", "AsyncUpsert",
                "AsyncDeleteOne", "AsyncDeleteMany", "AsyncRunCommand",
                "AsyncCreateIndex", "AsyncCreateIndexes", "AsyncDropIndex",
                "AsyncListIndexes", "AsyncDropCollection",
                "AsyncBulkWrite", "AsyncFindOneAndUpdate", "AsyncFindOneAndReplace",
                "AsyncFindOneAndDelete",
            }

            for _, name in ipairs(methods) do
                local fn = raw[name]
                mongo[name] = function(...)
                    return fn(mongo._current_db or "", ...)
                end
            end

            local function check_db(db)
                if type(db) ~= "string" then
                    return false, "db must be string"
                end
                local err = mongo._check_db(db)
                if err ~= "" then
                    return false, err
                end
                return true
            end

            local function make_await(get_async)
                return function(method, ...)
                    local co, ismain = coroutine.running()
                    if not co or ismain then
                        error("mongo.Await() must be called from a coroutine")
                    end

                    local args = table.pack(...)
                    local results = nil
                    local yielded = false

                    local function cb(...)
                        results = table.pack(...)
                        if yielded then
                            local ok, err = coroutine.resume(co)
                            if not ok then
                                error("[mongo.Await] resume failed: " .. tostring(err))
                            end
                        end
                    end

                    args[args.n + 1] = cb
                    local async_fn = get_async(method)
                    if not async_fn then
                        error("Unknown async method: " .. tostring(method))
                    end
                    async_fn(table.unpack(args, 1, args.n + 1))

                    if results == nil then
                        yielded = true
                        coroutine.yield()
                        yielded = false
                    end

                    return table.unpack(results, 1, results.n)
                end
            end

            function mongo.Use(db)
                local ok, err = check_db(db)
                if not ok then
                    return false, err
                end
                mongo._current_db = db
                return true
            end

            function mongo.Database()
                return mongo._current_db
            end

            mongo.Await = make_await(function(method)
                return mongo["Async" .. method]
            end)

            -- 语法糖：为每个异步方法生成 mongo.Sync<Name>(...)
            -- 等价于 mongo.Await("<Name>", ...)，必须在协程内调用。
            local sync_suffixes = { "Ping" }
            for _, name in ipairs(methods) do
                sync_suffixes[#sync_suffixes + 1] = name:sub(6)
            end
            for _, suffix in ipairs(sync_suffixes) do
                local method = suffix
                local key = "Sync" .. suffix
                if mongo[key] == nil then
                    mongo[key] = function(...)
                        return mongo.Await(method, ...)
                    end
                end
            end

            function mongo.Db(db)
                local ok, err = check_db(db)
                if not ok then
                    return nil, err
                end

                local h = { db = db }
                for _, name in ipairs(methods) do
                    local fn = raw[name]
                    h[name] = function(first, ...)
                        if first == h then
                            return fn(db, ...)
                        end
                        return fn(db, first, ...)
                    end
                end

                local ping = mongo.AsyncPing
                h.AsyncPing = function(first, ...)
                    if first == h then
                        return ping(...)
                    end
                    return ping(first, ...)
                end

                local h_await = make_await(function(method)
                    return h["Async" .. method]
                end)
                h.Await = function(first, ...)
                    if first == h then
                        return h_await(...)
                    end
                    return h_await(first, ...)
                end

                -- 句柄语法糖 h:Sync<Name>(...) / h.Sync<Name>(...)
                for _, suffix in ipairs(sync_suffixes) do
                    local method = suffix
                    local key = "Sync" .. suffix
                    if h[key] == nil then
                        h[key] = function(...)
                            local n = select('#', ...)
                            if n > 0 then
                                local first = ...
                                if first == h then
                                    if n == 1 then
                                        return h_await(method)
                                    end
                                    local rest = table.pack(...)
                                    return h_await(method,
                                                   table.unpack(rest, 2, n))
                                end
                            end
                            return h_await(method, ...)
                        end
                    end
                end
                return h
            end

            mongo._wrapped = true
        end
    )") != LUA_OK)
    {
        const char* msg = lua_tostring(L, -1);
        gb::log::Error(std::source_location::current(), "[MongoDB] failed to register mongo Lua wrappers: {}", msg ? msg : "unknown");
        lua_pop(L, 1);
    }

    gb::log::Info(std::source_location::current(), "MongoDB Lua API registered (async + await)");
}
