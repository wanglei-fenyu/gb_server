// ============================================================================
// gb.assembly.middleware — 头文件合并模块（S7）
// 源：common/middleware/redis/register_redis.h, common/middleware/redis/register_redis_internal.h, common/middleware/postgres/register_postgresql.h, common/middleware/mongodb/register_mongodb.h, common/middleware/mongodb/lua_bson.h
// ============================================================================
module;
#include <utility>
#include <vector>
#include <source_location>
#include <asio.hpp>
#include <asio/error.hpp>
#include <memory>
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

export module gb.assembly.middleware;
export import gb.base.define;
export import gb.base.log;
export import gb.middleware.redis;
export import gb.net.io;
export import gb.runtime.worker;
export import gb.script.core;
export {
/// 注册 Redis Lua API（在 _lua_() 中调用）。
///
/// 注册后 Lua 侧可使用全局 redis 表的异步 API：
/// @code
///   redis.Connect({host="127.0.0.1", port=6379})  -- 同步初始化连接池
///
///   -- 异步回调方式：
///   redis.AsyncSet("key", "value", function(err)
///       redis.AsyncGet("key", function(err2, val)
///           log.Info("got: " .. val)
///       end)
///   end)
///
///   -- 或使用 Lua 协程桥接：
///   local co = coroutine.create(function()
///       local err = redis.Await("Set", "key", "value")
///       local err2, val = redis.Await("Get", "key")
///       -- 语法糖等价写法：local err2, val = redis.SyncGet("key")
///       log.Info(val)
///   end)
///   coroutine.resume(co)
/// @endcode
/// 所有异步回调约定：callback(err, ...)，err="" 表示成功。
/// 未建连 / 参数非法时也会回调错误，避免协程 Await 永久挂起。
void register_redis(std::shared_ptr<Script>& scriptPtr);

/// 在受控关闭阶段关闭 Redis 连接池（释放 IO 线程等资源）。
/// 应在 Worker 任务排空后、Worker 线程 join 前调用。
void CloseRedisPool();

// Redis Lua API 注册内部共享声明（仅 register_redis*.cpp 使用，不对外暴露）。

// 全局 IO 上下文 / 连接池 / 配置解析 / 回调桥（实现见 register_redis_helpers.cpp）
RedisConnectionPool& GetRedisPool();
void                EnsureRedisIoThread();
std::once_flag&     GetRedisInitFlag();
bool                ParseConfig(const sol::table& cfg, RedisConfig& config, std::string& err);
RedisConnection*    GetConn();
sol::object         RedisValueToLua(lua_State* L, const RedisValue& v);

// ═════════════════════════════════════════════════════════════════════════════
// 辅助：将 Worker 线程回调桥接到 Worker 队列
// ═════════════════════════════════════════════════════════════════════════════

/// Lua 异步回调包装。
/// 在 IO 线程上收到回调，通过 Worker::Post 桥接到目标 Worker 线程。
///
/// ⚠️ 关键：sol::function 在协程上下文创建时会引用协程的 lua_State，
/// 导致后续 (*cb_)(args) 在协程栈上执行（而非主线程），
/// 从而与 coroutine.yield/resume 产生死锁。
/// 因此统一使用 sol::main_function —— 构造时把 lua_State 归一化到主线程
/// （registry 引用全局有效），回调始终在主 Lua 状态上安全执行。
class LuaCbBridge
{
public:
    /// 创建回调桥。shared_ptr 捕获 Worker 和 Lua function。
    static auto Create(gb::WorkerPtr w, sol::main_function cb)
        -> std::shared_ptr<LuaCbBridge>
    {
        auto b        = std::make_shared<LuaCbBridge>();
        b->cb_        = std::make_shared<sol::main_function>(std::move(cb));
        b->worker_    = std::move(w);
        return b;
    }

    /// 错误回调：未建连 / 参数非法等场景也要回调，避免 Await 永久挂起。
    /// 与其它回调一样投回发起 Worker 线程执行，第二个返回值为 nil。
    void PostError(const std::string& msg)
    {
        auto w = worker_.lock();
        if (!w) return;
        auto cb_ptr = cb_;
        w->Post([cb_ptr, msg]() {
            if (!cb_ptr->valid()) return;
            auto result = (*cb_ptr)(msg, sol::lua_nil);
            if (!result.valid())
            {
                sol::error err = result;
                gb::log::Error(std::source_location::current(), "[PostError] callback LUA ERROR: {}", err.what());
            }
        });
    }

    /// 无值回调: 仅传递 ec。
    void PostCb(RedisError ec)
    {
        auto w = worker_.lock();
        if (!w) return;
        auto cb_ptr = cb_;
        w->Post([cb_ptr, ec]() {
            if (cb_ptr->valid())
                (*cb_ptr)(ec ? ec.message : "");
        });
    }

    /// 有值回调: 传递 ec + 值。
    template <typename T>
    void PostCb(RedisError ec, T val)
    {
        auto w = worker_.lock();
        if (!w) return;
        auto cb_ptr = cb_;
        w->Post([cb_ptr, ec, val = std::move(val)]() mutable {
            if (cb_ptr->valid())
            {
                if (ec)
                    (*cb_ptr)(ec.message, std::move(val));
                else
                    (*cb_ptr)("", std::move(val));
            }
        });
    }

    /// 字符串回调。
    void PostCbStr(RedisError ec, std::string val)
    {
        auto w = worker_.lock();
        if (!w) return;
        auto cb_ptr = cb_;
        w->Post([cb_ptr, ec, val = std::move(val)]() mutable {
            if (cb_ptr->valid())
            {
                if (ec) (*cb_ptr)(ec.message, "");
                else    (*cb_ptr)("", std::move(val));
            }
        });
    }

    /// 布尔回调。
    void PostCbBool(RedisError ec, bool val)
    {
        auto w = worker_.lock();
        if (!w) { gb::log::Warn(std::source_location::current(), "[PostCbBool] worker expired"); return; }
        auto cb_ptr = cb_;
        w->Post([cb_ptr, ec, val]() {
            if (cb_ptr->valid())
            {
                sol::protected_function_result result;
                if (ec)
                    result = (*cb_ptr)(ec.message, val);
                else
                    result = (*cb_ptr)("", val);
                if (!result.valid())
                {
                    sol::error err = result;
                    gb::log::Error(std::source_location::current(), "[PostCbBool] callback LUA ERROR: {}", err.what());
                }
            }
        });
    }

    /// 向量回调。
    void PostCbStrVec(RedisError ec, std::vector<std::string> val)
    {
        auto w = worker_.lock();
        if (!w) return;
        auto cb_ptr = cb_;
        w->Post([cb_ptr, ec, val = std::move(val)]() mutable {
            if (cb_ptr->valid())
            {
                if (ec) (*cb_ptr)(ec.message, sol::nil);
                else    (*cb_ptr)("", sol::as_table(std::move(val)));
            }
        });
    }

    /// 双精度回调。
    void PostCbDouble(RedisError ec, double val)
    {
        auto w = worker_.lock();
        if (!w) return;
        auto cb_ptr = cb_;
        w->Post([cb_ptr, ec, val]() {
            if (cb_ptr->valid())
            {
                if (ec) (*cb_ptr)(ec.message, -1.0);
                else    (*cb_ptr)("", val);
            }
        });
    }

    /// 配对回调（member+score pairs → Lua table of {member, score}）。
    void PostCbPairs(RedisError ec,
                     std::vector<std::pair<std::string, double>> pairs)
    {
        auto w = worker_.lock();
        if (!w) return;
        auto cb_ptr = cb_;
        w->Post([cb_ptr, ec, pairs = std::move(pairs)]() mutable {
            if (!cb_ptr->valid()) return;
            if (ec)
            {
                (*cb_ptr)(ec.message, sol::nil);
                return;
            }
            lua_State* L = cb_ptr->lua_state();
            sol::state_view lua(L);
            sol::table t = lua.create_table();
            for (size_t i = 0; i < pairs.size(); i++)
            {
                sol::table entry = lua.create_table();
                entry["member"] = std::move(pairs[i].first);
                entry["score"]  = pairs[i].second;
                t[i + 1] = std::move(entry);
            }
            (*cb_ptr)("", std::move(t));
        });
    }

    /// 泛型回调（GenericResponse → Lua）。
    void PostCbGeneric(RedisError ec,
                       RedisConnection::GenericResponse resp)
    {
        auto w = worker_.lock();
        if (!w) return;
        auto cb_ptr = cb_;
        w->Post([cb_ptr, ec, resp = std::move(resp)]() mutable {
            if (!cb_ptr->valid()) return;
            if (ec)
                (*cb_ptr)(ec.message, sol::lua_nil);
            else
            {
                lua_State* L = cb_ptr->lua_state();
                (*cb_ptr)("", RedisValueToLua(L, resp));
            }
        });
    }

private:
    gb::WorkerWeakPtr                worker_;
    std::shared_ptr<sol::main_function>   cb_;
};

// ── 命令组注册入口（按命令类别分文件实现）──
void RegisterRedisConnection(sol::table& redis);  // 连接与连接池状态
void RegisterRedisKv(sol::table& redis);  // KV 异步
void RegisterRedisHash(sol::table& redis);  // Hash 异步
void RegisterRedisList(sol::table& redis);  // List 异步
void RegisterRedisZSet(sol::table& redis);  // Sorted Set 异步
void RegisterRedisKey(sol::table& redis);  // Key 管理异步
void RegisterRedisGeneric(sol::table& redis);  // 泛型异步命令
void RegisterRedisAwait(sol::table& redis);  // Lua 协程桥接

/// 注册 PostgreSQL Lua API（在 _lua_() 中调用）。
///
/// 注册后 Lua 侧可使用全局 pg 表的异步 API：
/// @code
///   pg.AsyncConnect({host="127.0.0.1", port=5432, user="postgres",
///                    password="123456", database="mydb"}, function(err, ok)
///       if ok then
///           pg.AsyncQuery("SELECT * FROM users", function(err, rows)
///               for _, row in ipairs(rows) do log.Info("name: " .. row.name) end
///           end)
///           pg.AsyncExecute("DELETE FROM users WHERE id = $1", 1, function(err, n)
///               log.Info("deleted: " .. n)
///           end)
///       end
///   end)
///
///   -- 或使用 Lua 协程桥接：
///   local co = coroutine.create(function()
///       local err, rows = pg.Await("Query", "SELECT * FROM users")
///       ...
///   end)
///   coroutine.resume(co)
/// @endcode
/// 所有异步回调约定：callback(err, ...)，err="" 表示成功。
void register_postgresql(std::shared_ptr<Script>& scriptPtr);

/// 在受控关闭阶段异步关闭全局 PG 连接（与 CloseRedisPool 对称）。
/// 应在共享 IO 池销毁前调用。
void ClosePgConnection();

/// 注册 MongoDB Lua API（在 _lua_() 中调用）。
///
/// 全局表 mongo，风格与 redis / pg 对齐：
/// @code
///   mongo.Connect({ host="127.0.0.1", port=27017,
///                   user="", password="", pool_size=4, op_threads=2 })
///   mongo.IsConnected() → boolean
///
///   -- 库名由业务代码自行定义（配置里不写库名/集合名）：
///   mongo.Use("<cluster>_game")               -- 设置当前 Worker 的默认库，返回 bool
///   mongo.Database()                   -- 当前默认库，未设置返回 nil
///   local h = mongo.Db("activity")     -- 绑定库的句柄，不受 mongo.Use 影响
///
///   -- 异步回调（callback(err, result)，err="" 成功，回调在发起 Worker 线程执行）：
///   mongo.AsyncInsertOne("player_saves", { _id = pid, level = 1 }, function(err, ok) end)
///   mongo.AsyncFindOne("player_saves", { _id = pid }, function(err, doc) end)
///   h:AsyncUpdateOne("items", { _id = id }, { ["$set"] = { n = 2 } }, function(err, res) end)
///   -- 可选 opts 表放在 callback 前：{ limit=, skip=, sort={}, projection={} }
///   -- 更新类 opts：{ upsert = true }
///
///   -- Lua 协程写法：
///   local err, doc = mongo.Await("FindOne", "player_saves", { _id = pid })
///   local err, doc = h:Await("FindOne", "items", { _id = id })
/// @endcode
/// 说明：输入表在调用线程立即转为 BSON；回调结果在 Worker 线程转为 Lua 表。
/// 未设置库且未用 mongo.Db 句柄时，异步调用立即回调 "database not set" 错误；
/// db / collection 名会做合法性校验（非法立即回调错误，不进入 op 线程）。
void register_mongodb(std::shared_ptr<Script>& scriptPtr);

// ============================================================================
// common/middleware/mongodb/lua_bson.h — Lua 表 ↔ BSON 转换
//
// 约定（与 Lua 5.4 整数语义配合，保证雪花 ID 等 int64 精确往返）：
//   - Lua integer → BSON int64；Lua number(浮点) → BSON double
//   - Lua string → BSON string；boolean → bool；nil → null
//   - 表：键为连续 1..n 且无其它键 → BSON array；其余非空表 → BSON document
//     （空表视为空 document；document 的键必须是字符串）
//   - 嵌套深度上限 64
//   - BSON int32/int64 → Lua integer；double → Lua number；null → nil
//   - ObjectId → 24 位十六进制字符串；Date → 毫秒整数；Decimal128 → 字符串
//   - Binary → Lua 字符串（原始字节）；Regex → { regex=, options= }
//   - Document → 表；Array → 表（1..n）
// ============================================================================


namespace gb::mongo
{

/// Lua 表（必须为 document 形态）→ BSON document。
bool LuaToBsonDocument(lua_State* L, int index,
                       std::optional<bsoncxx::document::value>& out, std::string& err);

/// Lua 表（数组形态：键为连续 1..n；空表按空数组处理）→ BSON array。
/// 用于聚合 pipeline、更新 pipeline、批量插入文档列表等。
bool LuaToBsonArray(lua_State* L, int index,
                    std::optional<bsoncxx::array::value>& out, std::string& err);

/// BSON 值 / 文档 / 数组 → Lua 对象（返回 sol::object 会提升到 Lua 栈顶）。
sol::object BsonValueToLua(lua_State* L, const bsoncxx::types::bson_value::view& value);
sol::object BsonDocumentToLua(lua_State* L, bsoncxx::document::view view);
sol::object BsonArrayToLua(lua_State* L, bsoncxx::array::view view);

} // namespace gb::mongo

void register_nats(std::shared_ptr<Script>& scriptPtr);
void register_etcd(std::shared_ptr<Script>& scriptPtr);

} // export
