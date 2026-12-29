module;
#include <cstdio>
#include <cstring>

#include <string>
#include <cstdlib>
#include <asio.hpp>
#include <asio/error.hpp>
#include <bsoncxx/array/value.hpp>
#include <bsoncxx/document/value.hpp>
#include <cstdint>
#include <async_simple/coro/Lazy.h>
#include <functional>
#include <memory>
#include <optional>
#include <utility>
#include <vector>
module gb.middleware.mongodb;
import gb.base.misc;
namespace gb
{

std::string MongoUriEncode(const std::string& s)
{
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size());
    for (const unsigned char c : s)
    {
        const bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                                (c >= '0' && c <= '9') || c == '-' || c == '.' ||
                                c == '_' || c == '~';
        if (unreserved)
        {
            out.push_back(static_cast<char>(c));
        }
        else
        {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

std::string MongoConfig::BuildUri() const
{
    std::string uri = "mongodb://";
    if (!user.empty())
    {
        uri += MongoUriEncode(user);
        if (!password.empty())
            uri += ":" + MongoUriEncode(password);
        uri += "@";
    }

    // 裸 IPv6 地址需要加方括号
    const bool bare_ipv6 =
        !host.empty() && host.find(':') != std::string::npos && host.front() != '[';
    if (bare_ipv6)
        uri += "[" + host + "]";
    else
        uri += host;
    if (port != 0)
        uri += ":" + std::to_string(port);
    // 配置里不写库名：URI 不携带 database 路径，库名每次操作显式传给 client[db][coll]
    uri += "/";

    std::string query;
    auto add_param = [&query](const std::string& kv) {
        if (!query.empty())
            query.push_back('&');
        query += kv;
    };
    if (!auth_source.empty())
        add_param("authSource=" + MongoUriEncode(auth_source));
    add_param("connectTimeoutMS=" + std::to_string(connect_timeout_ms));
    add_param("serverSelectionTimeoutMS=" + std::to_string(server_selection_timeout_ms));
    add_param("socketTimeoutMS=" + std::to_string(socket_timeout_ms));
    add_param("appName=gb_server");
    if (!query.empty())
        uri += "?" + query;
    return uri;
}

bool ValidateDatabaseName(const std::string& db, std::string& err)
{
    if (db.empty())
    {
        err = "database name is empty";
        return false;
    }
    if (db.size() > 63)
    {
        err = "database name too long (max 63 bytes)";
        return false;
    }
    static constexpr char kBad[] = "/\\. \"$*<>:|?";
    for (const unsigned char c : db)
    {
        if (c == 0 || std::strchr(kBad, static_cast<int>(c)) != nullptr)
        {
            err = "database name contains illegal character: " + db;
            return false;
        }
    }
    return true;
}

bool ValidateCollectionName(const std::string& coll, std::string& err)
{
    if (coll.empty())
    {
        err = "collection name is empty";
        return false;
    }
    if (coll.find('\0') != std::string::npos)
    {
        err = "collection name contains NUL";
        return false;
    }
    if (coll.front() == '$' || coll.find('$') != std::string::npos)
    {
        err = "collection name must not contain '$': " + coll;
        return false;
    }
    if (coll.rfind("system.", 0) == 0)
    {
        err = "collection name must not start with 'system.': " + coll;
        return false;
    }
    return true;
}

} // namespace gb
