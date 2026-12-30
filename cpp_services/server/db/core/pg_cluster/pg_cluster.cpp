module;
#include <source_location>
#include <algorithm>
#include <fstream>
#include <sstream>
#include <utility>

#include <string>
#include <vector>
#include <memory>
#include <cstdint>
#include <cstddef>
#include <asio.hpp>
#include <asio/error.hpp>
#include <functional>
#include <map>
#include <mutex>
#include <set>
module gb.server.db.core;
import gb.base.log;
import gb.base.metrics;
import gb.base.misc;
import gb.middleware.etcd;
import gb.middleware.postgres;
import gb.middleware.redis;
import gb.net.base;
namespace gb::db
{

namespace
{

/// 读取整个 SQL 文件；失败返回 false 并带原因。
bool ReadSqlFile(const std::string& path, std::string& out, std::string& err)
{
    std::ifstream in(path, std::ios::in | std::ios::binary);
    if (!in)
    {
        err = "无法读取 SQL 文件: \"" + path + "\"";
        return false;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    out = ss.str();
    if (out.empty())
    {
        err = "SQL 文件为空: \"" + path + "\"";
        return false;
    }
    return true;
}

std::string QuotedIdent(const std::string& id)
{
    return "\"" + id + "\"";
}

} // namespace

PgCluster::PgCluster(Asio::io_context& io_ctx, gb::DbConfig base, std::string schema,
                     std::vector<SqlDatabase> databases, std::string maintenance_database)
    : io_ctx_(io_ctx),
      base_(std::move(base)),
      schema_(std::move(schema)),
      databases_(std::move(databases)),
      maintenance_database_(std::move(maintenance_database))
{
    // 连接组构造期就创建：业务模块可在 Start 之前持有，连上即可用。
    for (const auto& db : databases_)
    {
        auto group = std::make_shared<gb::PgConnectionGroup>(io_ctx_);
        group->Init(base_.pool_size);
        groups_[db.name] = std::move(group);
    }
}

gb::DbConfig PgCluster::ConfigFor(const std::string& database, bool with_schema) const
{
    gb::DbConfig cfg = base_;
    cfg.database = database;
    if (!with_schema)
        cfg.schema.clear();
    return cfg;
}

std::shared_ptr<gb::PgConnectionGroup> PgCluster::Get(const std::string& database) const
{
    auto it = groups_.find(database);
    return it == groups_.end() ? nullptr : it->second;
}

void PgCluster::Fail(const ReadyCb& cb, const std::string& err)
{
    if (err.empty())
        return;
    if (!errors_.empty())
        errors_ += "; ";
    errors_ += err;
}

void PgCluster::Start(ReadyCb cb)
{
    if (databases_.empty())
    {
        if (cb) cb(false, "SQL 目录下没有库目录");
        return;
    }
    auto self = shared_from_this();
    maintenance_conn_ = std::make_shared<gb::PgConnection>(io_ctx_);
    // 维护库连接是一次性用途，不开自动重连；失败直接报错，不后台静默重试。
    maintenance_conn_->AsyncConnect(
        ConfigFor(maintenance_database_, false), [self, cb = std::move(cb)](bool ok) {
            if (!ok)
            {
                gb::log::Error(std::source_location::current(), "PgCluster: 维护库连接失败 (db={})，无法预创建业务库",
                          self->maintenance_database_);
                if (cb) cb(false, "维护库连接失败: " + self->maintenance_database_);
                return;
            }
            self->EnsureDatabase(0, cb);
        });
}

void PgCluster::EnsureDatabase(size_t index, const ReadyCb& cb)
{
    if (index >= databases_.size())
    {
        // 建库阶段结束，关掉维护库连接，开始逐库连库 + 迁移。
        auto self = shared_from_this();
        maintenance_conn_->AsyncClose([self, cb]() { self->ConnectDatabase(0, cb); });
        return;
    }
    const std::string name = databases_[index].name;
    auto self = shared_from_this();
    std::vector<gb::DbValue> params{gb::DbValue(name)};

    maintenance_conn_->AsyncQuery(
        "SELECT 1 FROM pg_database WHERE datname=$1", params,
        [self, index, name, cb](gb::DbResult res) {
            if (res.is_error())
            {
                gb::log::Error(std::source_location::current(), "PgCluster: 查询 pg_database 失败 (db={}): {}", name,
                          res.error().message);
                self->Fail(cb, "查询 pg_database 失败: " + name);
                self->EnsureDatabase(index + 1, cb);
                return;
            }
            if (res.rows_count() > 0)
            {
                gb::log::Info(std::source_location::current(), "PgCluster: database {} already exists, skip create", name);
                self->EnsureDatabase(index + 1, cb);
                return;
            }
            // CREATE DATABASE 不能进事务块，必须单独一条语句发送。
            self->maintenance_conn_->AsyncQuery(
                "CREATE DATABASE " + QuotedIdent(name),
                [self, index, name, cb](gb::DbResult r) {
                    if (r.is_error())
                    {
                        // 并发启动多个 db 实例时可能撞上 duplicate_database (42P04)，视为已存在。
                        const bool duplicate = r.error().message.find("already exists") !=
                                              std::string::npos;
                        if (duplicate)
                        {
                            gb::log::Info(std::source_location::current(), "PgCluster: database {} created by peer, skip", name);
                            self->EnsureDatabase(index + 1, cb);
                            return;
                        }
                        gb::log::Error(std::source_location::current(), "PgCluster: CREATE DATABASE {} failed: {}", name,
                                  r.error().message);
                        self->Fail(cb, "CREATE DATABASE 失败: " + name);
                        self->EnsureDatabase(index + 1, cb);
                        return;
                    }
                    gb::log::Info(std::source_location::current(), "PgCluster: database {} created", name);
                    self->EnsureDatabase(index + 1, cb);
                });
        });
}

void PgCluster::ConnectDatabase(size_t index, const ReadyCb& cb)
{
    if (index >= databases_.size())
    {
        if (cb) cb(failed_ == 0, errors_);
        return;
    }
    const std::string name = databases_[index].name;
    auto group = groups_[name];
    auto self = shared_from_this();
    group->ConnectPrimary(ConfigFor(name, true), [self, index, name, cb](bool ok) {
        if (!ok)
        {
            gb::log::Error(std::source_location::current(), "PgCluster: connect database {} failed", name);
            self->FinishDatabase(index, false, "连接 database 失败: " + name, cb);
            return;
        }
        gb::log::Info(std::source_location::current(), "PgCluster: postgres connected (db={}, schema={})", name, self->schema_);
        self->InitSchema(index, cb);
    });
}

void PgCluster::InitSchema(size_t index, const ReadyCb& cb)
{
    const std::string name = databases_[index].name;
    auto conn = groups_[name]->Primary();
    auto self = shared_from_this();
    conn->AsyncQuery("CREATE SCHEMA IF NOT EXISTS " + QuotedIdent(schema_),
                     [self, index, name, cb](gb::DbResult r) {
                         if (r.is_error())
                         {
                             gb::log::Error(std::source_location::current(), "PgCluster: CREATE SCHEMA failed (db={}): {}", name,
                                       r.error().message);
                             self->FinishDatabase(index, false, "CREATE SCHEMA 失败: " + name, cb);
                             return;
                         }
                         self->InitMigrationTable(index, cb);
                     });
}

void PgCluster::InitMigrationTable(size_t index, const ReadyCb& cb)
{
    const std::string name = databases_[index].name;
    auto conn = groups_[name]->Primary();
    auto self = shared_from_this();
    conn->AsyncQuery(
        "CREATE TABLE IF NOT EXISTS " + std::string(PgCatalog::kMigrationTable) + " ("
        "version INTEGER PRIMARY KEY, "
        "description TEXT NOT NULL, "
        "applied_at TIMESTAMPTZ NOT NULL DEFAULT now())",
        [self, index, name, cb](gb::DbResult r) {
            if (r.is_error())
            {
                gb::log::Error(std::source_location::current(), "PgCluster: 建 migration 记录表失败 (db={}): {}", name,
                          r.error().message);
                self->FinishDatabase(index, false, "建 migration 记录表失败: " + name, cb);
                return;
            }
            self->LoadApplied(index, cb);
        });
}

void PgCluster::LoadApplied(size_t index, const ReadyCb& cb)
{
    const std::string name = databases_[index].name;
    auto conn = groups_[name]->Primary();
    auto self = shared_from_this();
    conn->AsyncQuery(
        "SELECT version FROM " + std::string(PgCatalog::kMigrationTable),
        [self, index, name, cb](gb::DbResult r) {
            if (r.is_error())
            {
                gb::log::Error(std::source_location::current(), "PgCluster: 读取 migration 版本失败 (db={}): {}", name,
                          r.error().message);
                self->FinishDatabase(index, false, "读取 migration 版本失败: " + name, cb);
                return;
            }
            self->applied_.clear();
            gb::DbResult rows = r;
            for (size_t i = 0; i < rows.rows_count(); ++i)
            {
                gb::DbRow row = rows.next();
                if (row.field_count() > 0)
                    self->applied_.insert(static_cast<uint32_t>(row[0].as_int64()));
            }
            self->ApplyNext(index, 0, cb);
        });
}

void PgCluster::ApplyNext(size_t index, size_t mig_index, const ReadyCb& cb)
{
    const SqlDatabase& db = databases_[index];
    if (mig_index >= db.migrations.size())
    {
        FinishDatabase(index, true, "", cb);
        return;
    }
    const SqlMigration& mig = db.migrations[mig_index];
    if (applied_.count(mig.version))
    {
        ApplyNext(index, mig_index + 1, cb);
        return;
    }
    std::string sql, err;
    if (!ReadSqlFile(mig.path, sql, err))
    {
        gb::log::Error(std::source_location::current(), "PgCluster: {} (db={})", err, db.name);
        FinishDatabase(index, false, err, cb);
        return;
    }
    auto conn = groups_[db.name]->Primary();
    auto self = shared_from_this();
    // 单个文件整体一次发送：PG 的多语句请求天然包在隐式事务里，要么全成要么全回滚。
    conn->AsyncQuery(sql, [self, index, mig_index, cb](gb::DbResult r) {
        const SqlDatabase& db = self->databases_[index];
        const SqlMigration& mig = db.migrations[mig_index];
        if (r.is_error())
        {
            gb::log::Error(std::source_location::current(), "PgCluster: migration 失败 db={} file={}: {}", db.name, mig.filename,
                      r.error().message);
            self->FinishDatabase(index, false,
                                 "migration 失败 " + db.name + "/" + mig.filename, cb);
            return;
        }
        std::vector<gb::DbValue> params{gb::DbValue(static_cast<int64_t>(mig.version)),
                                        gb::DbValue(mig.description)};
        self->groups_[db.name]->Primary()->AsyncQuery(
            "INSERT INTO " + std::string(PgCatalog::kMigrationTable) +
                "(version, description) VALUES($1, $2) ON CONFLICT DO NOTHING",
            params, [self, index, mig_index, cb](gb::DbResult ins) {
                const SqlDatabase& db = self->databases_[index];
                const SqlMigration& mig = db.migrations[mig_index];
                if (ins.is_error())
                {
                    gb::log::Error(std::source_location::current(), "PgCluster: 记录 migration 版本失败 db={} V{}: {}", db.name,
                              mig.version, ins.error().message);
                    self->FinishDatabase(index, false, "记录 migration 版本失败: " + db.name, cb);
                    return;
                }
                gb::log::Info(std::source_location::current(), "PgCluster: migration applied db={} V{} ({})", db.name, mig.version,
                         mig.filename);
                self->ApplyNext(index, mig_index + 1, cb);
            });
    });
}

void PgCluster::FinishDatabase(size_t index, bool ok, const std::string& err,
                               const ReadyCb& cb)
{
    if (!ok)
    {
        ++failed_;
        Fail(cb, err);
    }
    else
    {
        // 该库 DDL / migration 已在主连接上跑完，此时并行补齐其余连接；
        // 建连失败由连接级自动重连自愈，不阻塞后续库，也不影响 ReadyCb。
        const std::string& name = databases_[index].name;
        groups_[name]->ConnectRest(ConfigFor(name, true));
    }
    ConnectDatabase(index + 1, cb);
}

void PgCluster::AsyncClose()
{
    if (closed_)
        return;
    closed_ = true;
    for (auto& [name, group] : groups_)
    {
        if (group) group->AsyncClose([]() {});
    }
    if (maintenance_conn_)
        maintenance_conn_->AsyncClose([]() {});
}

} // namespace gb::db
