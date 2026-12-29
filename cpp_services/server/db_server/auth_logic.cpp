#include "gb_base_prelude.h"
import gb.base.security;

#include "auth_logic.h"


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
