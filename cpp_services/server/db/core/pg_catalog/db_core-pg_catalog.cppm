// ============================================================================
// gb.server.db.core : pg_catalog — SqlMigration/SqlDatabase/PgCatalog 库表目录
// ============================================================================
module;
#include <cstdint>
#include <string>
#include <vector>

export module gb.server.db.core : pg_catalog;
import gb.base.metrics;
import gb.base.misc;
import gb.middleware.etcd;
import gb.middleware.postgres;
import gb.middleware.redis;
import gb.net.base;
export {
// ============================================================================
// server/db/core/pg_catalog/db_core-pg_catalog.cppm — SQL 文件目录契约（纯逻辑，不碰 PG / 网络）
//
// 唯一事实源是 resource/sql/ 目录：
//   resource/sql/<database>/V<序号>__<描述>.sql
//     - 目录名 = PostgreSQL 的 database 名（user / game / order ...）
//     - 文件名 = migration 版本，按序号升序执行，从 1 开始连续
// 加一个库 = 加一个目录；改表结构 = 加一个 V002__*.sql；配置零改动。
//
// 本类只负责扫描与校验，产出给 PgCluster 消费；不读文件内容、不连数据库。
// 业务专属契约放 server/db/，不进 common/（common 只放公共通用与中间件接入）。
// ============================================================================

namespace gb::db
{

struct SqlMigration
{
    uint32_t    version{0};
    std::string path;        ///< 文件完整路径（供 PgCluster 读取内容）
    std::string filename;
    std::string description;
};

struct SqlDatabase
{
    std::string              name;
    std::string              dir;
    std::vector<SqlMigration> migrations; ///< 按 version 升序
};

class PgCatalog
{
public:
    /// 扫描 root 下的所有库目录；失败返回 false 且 err 带具体路径与原因。
    static bool Load(const std::string& root, std::vector<SqlDatabase>& out, std::string& err);

    /// 解析 "V001__init.sql" 这类文件名（单测可直接注入）。
    static bool ParseMigrationFile(const std::string& filename, SqlMigration& out,
                                   std::string& err);

    /// PG 标识符白名单：^[a-z_][a-z0-9_]*$，长度 <= 63。
    /// 库名 / schema 名都要过它，避免把配置内容拼进 DDL 造成注入。
    static bool IsValidIdentifier(const std::string& name);

    /// 版本记录表名（建在目标 schema 里，由 PgCluster 维护）。
    static constexpr const char* kMigrationTable = "schema_migrations";
};

} // namespace gb::db
} // export
