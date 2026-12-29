module;

#include <string>
#include <asio.hpp>
#include <asio/error.hpp>
#include <asio/steady_timer.hpp>
#include <hiredis/hiredis.h>
#include <hiredis/async.h>
#include <cstdint>
#include <utility>
#include <vector>
#include <memory>
#include <atomic>
#include <cmath>
#include <functional>
#include <unordered_map>
#include <async_simple/Future.h>
#include <async_simple/Promise.h>
#include <async_simple/coro/Lazy.h>
#include <mutex>
module gb.middleware.redis;
import gb.base.config;
import gb.base.define;
import gb.base.log;
import gb.base.misc;
import gb.net.base;
namespace gb
{

bool LoadRedisConfig(RedisConfig& cfg, std::string& err)
{
    auto* loader = gb::config::ConfigLoader::Instance();
    if (!loader->Load(err))
        return false;

    auto text = [&](const std::string& path) -> std::string {
        std::string v;
        (void)loader->GetString(path, v, err, false);
        return v;
    };

    cfg      = RedisConfig{};
    cfg.host = text("redis.host");
    if (cfg.host.empty())
    {
        err = "config.yml: redis.host 缺失或为空";
        return false;
    }
    const std::string port_str = text("redis.port");
    if (!port_str.empty())
    {
        if (!strutil::parse_port(port_str, cfg.port))
        {
            err = "config.yml: redis.port 非法: \"" + port_str + "\"（应为 1..65535）";
            return false;
        }
    }
    else
        cfg.port = 6379;

    {
        const std::string raw_password = text("redis.password");
        cfg.password.clear();
        if (!raw_password.empty())
        {
            std::string pwd_err;
            if (!gb::config::ResolveSecret(raw_password, cfg.password, pwd_err))
            {
                err = "config.yml: redis.password: " + pwd_err;
                return false;
            }
        }
        auto is_loopback = [](const std::string& h) {
            return h == "127.0.0.1" || h == "localhost" || h == "::1";
        };
        if (cfg.password.empty() && !is_loopback(cfg.host))
        {
            err = "config.yml: redis.password 为空：非本机 Redis（" + cfg.host +
                  "）必须配置密码（在 .env 中设置 GB_REDIS_PASSWORD）";
            return false;
        }
    }

    auto parse_int_field = [&](const std::string& path, int& out, int lo, int hi) -> bool {
        int v = 0;
        if (!loader->GetInt(path, v, lo, hi, err, false))
            return false;
        if (v != 0 || loader->Has(path))
            out = v;
        return true;
    };
    if (!parse_int_field("redis.db", cfg.db_index, 0, 15))
        return false;
    if (!parse_int_field("redis.pool_size", cfg.pool_size, 1, 64))
        return false;
    if (!parse_int_field("redis.timeout", cfg.timeout_ms, 100, 600000))
        return false;
    err.clear();
    return true;
}

} // namespace gb
