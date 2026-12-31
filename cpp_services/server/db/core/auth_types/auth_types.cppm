// ============================================================================
// gb.server.db.core : auth_types — AuthCode/RegisterResult/LoginResult 与用户名密码校验
// ============================================================================
module;
#include <cstdint>
#include <string>

export module gb.server.db.core : auth_types;
import gb.base.metrics;
import gb.base.misc;
import gb.middleware.etcd;
import gb.middleware.postgres;
import gb.middleware.redis;
import gb.net.base;
export {
// ============================================================================
// server/db/core/auth_types/auth_types.cppm — 账号逻辑的纯函数部分（无 PG / Redis / HTTP）
//
// AuthService 与 HTTP / NATS 适配层共用这些规则，保证两条入口行为一致。
// ============================================================================

namespace gb::db
{

enum class AuthCode
{
    Ok                = 0,
    InvalidInput      = 1,
    UserExists        = 2,
    InvalidCredentials= 3,
    InternalError     = 4,
    GatewayNotFound   = 5,
    InvalidSession    = 6, ///< 会话 token 无效/过期/已被顶号
    RouteMismatch     = 7, ///< 会话激活时当前路由不是本次登录的 epoch（或尚未写入）
};

struct RegisterResult
{
    AuthCode    code{AuthCode::InternalError};
    std::string message;
    uint64_t    player_id{0};
};

struct LoginResult
{
    AuthCode    code{AuthCode::InternalError};
    std::string message;
    uint64_t    player_id{0};
    std::string token;
    std::string gateway;
    int64_t     expires_in{0};
};

struct VerifyResult
{
    AuthCode    code{AuthCode::InternalError};
    std::string message;
    uint64_t    player_id{0};
    std::string username;
};

/// 登录链最后一步「激活会话」的结果：0=ok 1=参数/路由不匹配 2=内部错误。
struct ActivateResult
{
    AuthCode    code{AuthCode::InternalError};
    std::string message;
    uint64_t    player_id{0};
    uint64_t    epoch{0};
};

const char* CodeName(AuthCode code);

/// 用户名：3..32 位字母数字/下划线，首字符必须为字母。
bool ValidateUsername(const std::string& username, std::string& err);
/// 密码：8..128 字节，禁止空白字符。
bool ValidatePassword(const std::string& password, std::string& err);

// 玩家 ID 由 AuthService 在注册时通过 common 的雪花生成器分配
// （APP_DB + db 实例号，见 misc/snowflake.h）；登录按 username 查 players 拿回同一 ID。

} // namespace gb::db
} // export
