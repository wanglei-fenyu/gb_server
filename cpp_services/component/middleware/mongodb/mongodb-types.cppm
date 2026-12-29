// ============================================================================
// gb.middleware.mongodb : types — MongoError/MongoStatus/各操作结果与选项结构
// ============================================================================
module;
#include <bsoncxx/array/value.hpp>
#include <bsoncxx/document/value.hpp>
#include <cstdint>
#include <string>
#include <optional>
#include <utility>
#include <vector>

export module gb.middleware.mongodb : types;
import gb.base.misc;
export {
namespace gb
{

namespace MongoError
{
constexpr int Ok             = 0;
constexpr int NotInitialized = -1;   // 未 Init / 已 Shutdown
constexpr int QueueFull      = -2;   // op 队列已满
constexpr int Closed         = -3;   // 正在关闭
constexpr int InvalidArg     = -4;   // 参数非法（空集合名等）
constexpr int DriverError    = -5;   // 驱动/网络/服务端错误（message 带详情）
} // namespace MongoError

struct MongoStatus
{
    int         code{MongoError::Ok};
    std::string message;

    bool ok() const noexcept { return code == MongoError::Ok; }
};

struct MongoUpdateResult
{
    int64_t matched{0};
    int64_t modified{0};
    bool    upserted{false};
};

/// InsertMany 结果：inserted=写入条数；ids=每个文档的 _id 文本（ObjectId→hex，
/// 字符串/整数/浮点→文本，其它类型为空串）
struct MongoInsertManyResult
{
    int64_t                  inserted{0};
    std::vector<std::string> ids;
};

/// 批量写结果（bulkWrite 聚合计数）
struct MongoBulkResult
{
    int64_t inserted{0};
    int64_t matched{0};
    int64_t modified{0};
    int64_t deleted{0};
    int64_t upserted{0};
};

/// 批量写单条操作类型
enum class MongoBulkOpKind
{
    InsertOne,
    UpdateOne,
    UpdateMany,
    ReplaceOne,
    DeleteOne,
    DeleteMany,
};

/// 批量写单条操作；按 kind 取用字段：
///   InsertOne      → doc
///   UpdateOne/Many → filter + (update 或 pipeline 二选一) + upsert
///   ReplaceOne     → filter + doc + upsert
///   DeleteOne/Many → filter
struct MongoBulkOp
{
    MongoBulkOpKind                         kind{MongoBulkOpKind::InsertOne};
    std::optional<bsoncxx::document::value> doc;
    std::optional<bsoncxx::document::value> filter;
    std::optional<bsoncxx::document::value> update;
    std::optional<bsoncxx::array::value>    pipeline;
    bool                                    upsert{false};
};

/// findOneAndUpdate / findOneAndReplace / findOneAndDelete 选项
struct MongoFindOneAndModifyOptions
{
    bool                                    return_after{false}; // false=改前，true=改后
    bool                                    upsert{false};
    std::optional<bsoncxx::document::value> sort;
    std::optional<bsoncxx::document::value> projection;
};

/// Aggregation 选项（Lua 表 { allow_disk_use = true, batch_size = 1000 }）
struct MongoAggregateOptions
{
    bool    allow_disk_use{false};
    int32_t batch_size{0}; // 0 = 驱动默认
};

/// 索引定义（Lua createIndex 的 keys + { name, unique, sparse }）
struct MongoIndexSpec
{
    bsoncxx::document::value keys;
    std::string              name; // 空 = 服务端按 keys 自动命名
    bool                     unique{false};
    bool                     sparse{false};

    MongoIndexSpec(bsoncxx::document::value k, std::string n = {}, bool u = false,
                   bool s = false)
        : keys(std::move(k)), name(std::move(n)), unique(u), sparse(s)
    {
    }
};

/// Find 选项（Lua 表 { limit=, skip=, sort={...}, projection={...} }）
struct MongoFindOptions
{
    int64_t limit{0};        // 0 = 不限制
    int64_t skip{0};
    std::optional<bsoncxx::document::value> sort;
    std::optional<bsoncxx::document::value> projection;
};
}
} // export
