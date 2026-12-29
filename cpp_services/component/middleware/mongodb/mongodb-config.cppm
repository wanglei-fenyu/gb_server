// ============================================================================
// gb.middleware.mongodb : config — MongoConfig 与 config.yml mongodb: 段加载
// ============================================================================
module;
#include <cstdint>
#include <string>

export module gb.middleware.mongodb : config;
import gb.base.misc;
export {
// ============================================================================
// cpp_services/component/middleware/mongodb/mongodb-config.cppm — MongoDB 连接配置
//
// 只描述连接与连接池参数，不含驱动类型；URI 组装是纯逻辑，可单测。
// 配置里不出现业务库名 / 集合名：库名由业务调用时通过 mongo.Use / mongo.Db
// 或 MongoManager 的显式 db 参数传入，集合名是每次调用的参数，均由业务代码自行定义。
// config.yml 加载见 mongo_config_loader.h，Lua 表解析见 register_mongodb.cpp。
// ============================================================================

namespace gb
{

struct MongoConfig
{
    std::string host{"127.0.0.1"};
    uint16_t    port{27017};
    std::string user;
    std::string password;
    /// 认证库；为空时驱动默认使用 db 或 admin
    std::string auth_source;

    /// 连接池大小（mongocxx::pool 最大并发 client 数），1..64
    int pool_size{4};
    /// 执行阻塞 mongocxx 调用的 op 线程数，1..16
    int op_threads{2};
    /// 待执行任务队列上限（满则快速失败，不阻塞 Worker），1..65536
    int queue_capacity{256};

    int connect_timeout_ms{5000};
    int server_selection_timeout_ms{5000};
    int socket_timeout_ms{10000};

    /// 组装 mongodb:// URI（含认证转义、超时与 appName 参数；不含库名）。
    std::string BuildUri() const;
};

/// RFC 3986 百分号编码（用于 URI userinfo / 参数值）。
std::string MongoUriEncode(const std::string& s);

/// 校验 MongoDB database 名：非空、≤63 字节、不含 /\. "$*<>:|? 和 NUL。
bool ValidateDatabaseName(const std::string& db, std::string& err);

/// 校验 collection 名：非空、不含 NUL 与 '$'、不以 system. 开头。
bool ValidateCollectionName(const std::string& coll, std::string& err);

} // namespace gb

// ============================================================================
// cpp_services/component/middleware/mongodb/mongodb-config.cppm — config.yml mongodb: 段加载
//
// 与 redis_config_loader 对称：只读 ConfigLoader，不触碰网络；
// 口令支持 .env / ${VAR} / file:PATH（经 ResolveSecret）。
// ============================================================================


namespace gb
{

/// 从 config.yml 的 mongodb: 段加载并校验配置；失败返回 false 并填 err。
/// 配置缺失时不报错以外的副作用——是否需要启用以调用方是否调用为准。
bool LoadMongoConfig(MongoConfig& cfg, std::string& err);

} // namespace gb
} // export
