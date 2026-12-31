module;

#include <string>
#include <asio.hpp>
#include <asio/error.hpp>
#include <cstdint>
#include <memory>
#include <functional>
#include <map>
#include <mutex>
#include <utility>
#include <vector>
#include <set>
module gb.server.db.core;
import gb.base.metrics;
import gb.base.misc;
import gb.base.security;
import gb.middleware.etcd;
import gb.middleware.postgres;
import gb.middleware.redis;
import gb.net.base;
namespace gb::db
{

const char* CodeName(AuthCode code)
{
    switch (code)
    {
        case AuthCode::Ok:                 return "ok";
        case AuthCode::InvalidInput:       return "invalid input";
        case AuthCode::UserExists:         return "username already exists";
        case AuthCode::InvalidCredentials: return "invalid credentials";
        case AuthCode::InternalError:      return "internal error";
        case AuthCode::GatewayNotFound:    return "gateway not found";
        case AuthCode::InvalidSession:     return "invalid session";
        case AuthCode::RouteMismatch:      return "route mismatch";
    }
    return "unknown";
}

bool ValidateUsername(const std::string& username, std::string& err)
{
    // 与 HTTP 路径共用同一套规则（gb::security 为纯函数，无 IO 依赖）
    return gb::security::ValidateUsername(username, err);
}

bool ValidatePassword(const std::string& password, std::string& err)
{
    return gb::security::ValidatePassword(password, err);
}

} // namespace gb::db
