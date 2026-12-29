module;
#include <stdexcept>
#include <string>

#include <cstdint>
#include <cstddef>
#include <asio.hpp>
#include <asio/error.hpp>
#include <bsoncxx/array/value.hpp>
#include <bsoncxx/document/value.hpp>
#include <async_simple/coro/Lazy.h>
#include <functional>
#include <memory>
#include <optional>
#include <utility>
#include <vector>
module gb.middleware.mongodb;
import gb.base.config;
import gb.base.misc;
namespace gb
{

bool LoadMongoConfig(MongoConfig& cfg, std::string& err)
{
    auto* loader = gb::config::ConfigLoader::Instance();
    if (!loader->Load(err))
        return false;

    auto text = [&](const std::string& path) -> std::string {
        std::string v;
        (void)loader->GetString(path, v, err, false);
        return v;
    };

    cfg             = MongoConfig{};
    cfg.host        = text("mongodb.host");
    if (cfg.host.empty())
    {
        err = "config.yml: mongodb.host 缺失或为空";
        return false;
    }

    const std::string port_str = text("mongodb.port");
    if (!port_str.empty())
    {
        int port = 0;
        try
        {
            size_t pos = 0;
            port       = std::stoi(port_str, &pos);
            if (pos != port_str.size() || port < 1 || port > 65535)
                throw std::out_of_range("port");
        }
        catch (...)
        {
            err = "config.yml: mongodb.port 非法: \"" + port_str + "\"（应为 1..65535）";
            return false;
        }
        cfg.port = static_cast<uint16_t>(port);
    }

    cfg.user = text("mongodb.user");
    {
        const std::string raw_password = text("mongodb.password");
        cfg.password.clear();
        if (!raw_password.empty())
        {
            std::string pwd_err;
            if (!gb::config::ResolveSecret(raw_password, cfg.password, pwd_err))
            {
                err = "config.yml: mongodb.password: " + pwd_err;
                return false;
            }
        }
        auto is_loopback = [](const std::string& h) {
            return h == "127.0.0.1" || h == "localhost" || h == "::1";
        };
        if (!cfg.user.empty() && cfg.password.empty())
        {
            err = "config.yml: mongodb.user 非空但 mongodb.password 为空"
                  "（在 .env 中设置 GB_MONGO_PASSWORD）";
            return false;
        }
        if (cfg.user.empty() && !cfg.password.empty())
        {
            err = "config.yml: mongodb.password 非空但 mongodb.user 为空";
            return false;
        }
        if (cfg.password.empty() && !is_loopback(cfg.host))
        {
            err = "config.yml: mongodb.password 为空：非本机 MongoDB（" + cfg.host +
                  "）必须配置密码（在 .env 中设置 GB_MONGO_PASSWORD）";
            return false;
        }
    }
    cfg.auth_source = text("mongodb.auth_source");

    auto parse_int_field = [&](const std::string& path, int& out, int lo, int hi) -> bool {
        int v = 0;
        if (!loader->GetInt(path, v, lo, hi, err, false))
            return false;
        if (v != 0 || loader->Has(path))
            out = v;
        return true;
    };
    if (!parse_int_field("mongodb.pool_size", cfg.pool_size, 1, 64))
        return false;
    if (!parse_int_field("mongodb.op_threads", cfg.op_threads, 1, 16))
        return false;
    if (!parse_int_field("mongodb.queue_capacity", cfg.queue_capacity, 1, 65536))
        return false;
    if (!parse_int_field("mongodb.connect_timeout_ms", cfg.connect_timeout_ms, 100, 600000))
        return false;
    if (!parse_int_field("mongodb.server_selection_timeout_ms", cfg.server_selection_timeout_ms,
                         100, 600000))
        return false;
    if (!parse_int_field("mongodb.socket_timeout_ms", cfg.socket_timeout_ms, 100, 600000))
        return false;

    err.clear();
    return true;
}

} // namespace gb
