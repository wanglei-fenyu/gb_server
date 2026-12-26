#include "auth_logic.h"

#include "misc/player_picker.h"
#include "security/credentials.h"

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

uint64_t MakePlayerId(const std::string& username)
{
    return gb::PlayerPicker::Hash("player:" + username);
}

} // namespace gb::db
