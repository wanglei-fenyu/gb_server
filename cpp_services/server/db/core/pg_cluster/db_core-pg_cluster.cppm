// ============================================================================
// gb.server.db.core : pg_cluster — PgCluster 集群连接
// ============================================================================
module;
#include <cstddef>
#include <asio.hpp>
#include <asio/error.hpp>
#include <cstdint>
#include <string>
#include <memory>
#include <functional>
#include <map>
#include <vector>
#include <set>

export module gb.server.db.core : pg_cluster;
import gb.base.metrics;
import gb.base.misc;
import gb.middleware.etcd;
import gb.middleware.postgres;
import gb.middleware.redis;
import gb.net.base;
import :pg_catalog;
export {
// ============================================================================
// server/db/core/pg_cluster/db_core-pg_cluster.cppm — 一个 PG 实例上的多 database 集群
//
// 职责（业务专属，放 server/db/ 而非 common/）：
//   1. 用维护库连接查 pg_database，缺哪个 CREATE DATABASE 哪个（存在就跳过）
//   2. 每个 database 一个 PgConnectionGroup（pool_size 条连接），共享
//      host/port/user/password，只换 dbname；连接串带
//      options=-csearch_path=<schema>，dev/test/prod 环境隔离
//   3. 每个库按 <schema>.schema_migrations 记录，顺序执行未跑过的 V<序号>__*.sql
//
// 全部走异步回调 API，不阻塞启动线程；连接组对象在构造时就创建，
// Get() 可立即返回给 AuthService 等业务模块持有，等 Start() 连上后即可用。
// 启动期 DDL / migration 只在连接组的 Primary() 上串行执行，其余连接
// 在该库就绪后并行补齐，因此不会重复跑版本脚本。
// ============================================================================


namespace gb::db
{

class PgCluster final : public std::enable_shared_from_this<PgCluster>
{
public:
    using ReadyCb = std::function<void(bool ok, const std::string& err)>;

    /// @param base                共享连接参数（database 字段会被逐个覆盖）
    /// @param schema              环境 schema（dev/test/prod），已过标识符白名单
    /// @param maintenance_database 建库时连的库（通常是 postgres），不带 search_path
    PgCluster(Asio::io_context& io_ctx, gb::DbConfig base, std::string schema,
              std::vector<SqlDatabase> databases, std::string maintenance_database);

    /// 异步启动：建库 → 连库 → 跑 migration，完成时回调（可能跨多个 IO 回调）。
    void Start(ReadyCb cb);
    /// 关闭全部连接（幂等）。
    void AsyncClose();

    /// 取某个 database 的连接组；未声明的库返回 nullptr。
    std::shared_ptr<gb::PgConnectionGroup> Get(const std::string& database) const;
    const std::string& schema() const { return schema_; }
    const std::vector<SqlDatabase>& databases() const { return databases_; }

private:
    gb::DbConfig ConfigFor(const std::string& database, bool with_schema) const;

    void EnsureDatabase(size_t index, const ReadyCb& cb);
    void ConnectDatabase(size_t index, const ReadyCb& cb);
    void InitSchema(size_t index, const ReadyCb& cb);
    void InitMigrationTable(size_t index, const ReadyCb& cb);
    void LoadApplied(size_t index, const ReadyCb& cb);
    void ApplyNext(size_t index, size_t mig_index, const ReadyCb& cb);
    void FinishDatabase(size_t index, bool ok, const std::string& err, const ReadyCb& cb);
    void Fail(const ReadyCb& cb, const std::string& err);

    Asio::io_context&                                  io_ctx_;
    gb::DbConfig                                       base_;
    std::string                                        schema_;
    std::vector<SqlDatabase>                           databases_;
    std::string                                        maintenance_database_;
    std::shared_ptr<gb::PgConnection>                  maintenance_conn_;
    std::map<std::string, std::shared_ptr<gb::PgConnectionGroup>> groups_;
    /// 当前库已执行的版本（串行迁移，无需加锁）。
    std::set<uint32_t>                                 applied_;
    size_t                                             failed_{0};
    std::string                                        errors_;
    bool                                               closed_{false};
};

} // namespace gb::db
} // export
