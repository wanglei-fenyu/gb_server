module;
#include <algorithm>
#include <filesystem>
#include <system_error>

#include <string>
#include <vector>
#include <utility>
#include <cstdint>
#include <cstddef>
#include <asio.hpp>
#include <asio/error.hpp>
#include <memory>
#include <functional>
#include <map>
#include <mutex>
#include <set>
module gb.server.db.core;
import gb.base.metrics;
import gb.base.misc;
import gb.middleware.etcd;
import gb.middleware.postgres;
import gb.middleware.redis;
import gb.net.base;
namespace gb::db
{
namespace fs = std::filesystem;

bool PgCatalog::IsValidIdentifier(const std::string& name)
{
    if (name.empty() || name.size() > 63)
        return false;
    const char first = name.front();
    if (!(first == '_' || (first >= 'a' && first <= 'z')))
        return false;
    for (char c : name)
    {
        if (!(c == '_' || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')))
            return false;
    }
    return true;
}

bool PgCatalog::ParseMigrationFile(const std::string& filename, SqlMigration& out,
                                   std::string& err)
{
    constexpr const char* kSuffix = ".sql";
    const std::string expect = "V<序号>__<描述>.sql";
    if (filename.size() <= 7 || filename.substr(filename.size() - 4) != kSuffix)
    {
        err = "SQL 文件名不合法: \"" + filename + "\"（应为 " + expect + "）";
        return false;
    }
    if (filename.front() != 'V')
    {
        err = "SQL 文件名必须以 V 开头: \"" + filename + "\"（应为 " + expect + "）";
        return false;
    }
    const size_t sep = filename.find("__", 1);
    if (sep == std::string::npos || sep == 1)
    {
        err = "SQL 文件名缺少 V<序号>__ 前缀: \"" + filename + "\"（应为 " + expect + "）";
        return false;
    }
    const std::string digits = filename.substr(1, sep - 1);
    for (char c : digits)
    {
        if (c < '0' || c > '9')
        {
            err = "SQL 版本号必须是数字: \"" + filename + "\"";
            return false;
        }
    }
    if (digits.size() > 6)
    {
        err = "SQL 版本号过大: \"" + filename + "\"（上限 999999）";
        return false;
    }
    const uint32_t version = static_cast<uint32_t>(std::stoul(digits));
    if (version == 0)
    {
        err = "SQL 版本号必须从 1 开始: \"" + filename + "\"";
        return false;
    }
    const std::string desc = filename.substr(sep + 2, filename.size() - sep - 2 - 4);
    if (desc.empty())
    {
        err = "SQL 文件名缺少描述: \"" + filename + "\"";
        return false;
    }
    for (char c : desc)
    {
        const bool ok = (c == '_') || (c >= 'a' && c <= 'z') ||
                        (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
        if (!ok)
        {
            err = "SQL 描述只允许字母/数字/下划线: \"" + filename + "\"";
            return false;
        }
    }
    out = SqlMigration{version, "", filename, desc};
    return true;
}

bool PgCatalog::Load(const std::string& root, std::vector<SqlDatabase>& out, std::string& err)
{
    out.clear();
    std::error_code ec;
    if (!fs::is_directory(root, ec) || ec)
    {
        err = "SQL 目录不存在或不是目录: \"" + root + "\"";
        return false;
    }

    std::vector<fs::path> dirs;
    for (const auto& entry : fs::directory_iterator(root, ec))
    {
        if (ec)
        {
            err = "扫描 SQL 目录失败: \"" + root + "\": " + ec.message();
            return false;
        }
        if (entry.is_directory())
            dirs.push_back(entry.path());
    }
    std::sort(dirs.begin(), dirs.end());

    for (const auto& dir : dirs)
    {
        const std::string name = dir.filename().string();
        if (!IsValidIdentifier(name))
        {
            err = "SQL 库目录名非法: \"" + name + "\"（应为 ^[a-z_][a-z0-9_]*$ 且 <=63 字符）";
            return false;
        }
        SqlDatabase db;
        db.name = name;
        db.dir  = dir.string();

        for (const auto& entry : fs::directory_iterator(dir, ec))
        {
            if (ec)
            {
                err = "扫描 SQL 库目录失败: \"" + dir.string() + "\": " + ec.message();
                return false;
            }
            if (!entry.is_regular_file())
                continue;
            const std::string filename = entry.path().filename().string();
            if (filename.size() <= 4 || filename.substr(filename.size() - 4) != ".sql")
                continue; // 允许目录里放 README 等非 SQL 说明文件

            SqlMigration mig;
            if (!ParseMigrationFile(filename, mig, err))
            {
                err = "库 " + name + ": " + err;
                return false;
            }
            mig.path = entry.path().string();
            db.migrations.push_back(std::move(mig));
        }

        if (db.migrations.empty())
        {
            err = "SQL 库目录没有任何 V<序号>__*.sql: \"" + dir.string() + "\"";
            return false;
        }
        std::sort(db.migrations.begin(), db.migrations.end(),
                  [](const SqlMigration& a, const SqlMigration& b) {
                      return a.version < b.version;
                  });
        for (size_t i = 0; i < db.migrations.size(); ++i)
        {
            if (db.migrations[i].version != i + 1)
            {
                err = "库 " + name + " 的 SQL 版本不连续或重复: 期望 V" +
                      std::to_string(i + 1) + "，实际 " + db.migrations[i].filename;
                return false;
            }
        }
        out.push_back(std::move(db));
    }

    if (out.empty())
    {
        err = "SQL 目录下没有库目录: \"" + root + "\"";
        return false;
    }
    return true;
}

} // namespace gb::db
