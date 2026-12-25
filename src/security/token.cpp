#include "security/token.h"
#include "security/crypto_util.h"

namespace gb::security
{

std::string GenerateSessionToken()
{
    return RandomHex(kSessionTokenBytes);
}

std::string HashSessionToken(std::string_view token)
{
    if (token.empty())
        return {};
    return Sha256Hex(token);
}

bool IsWellFormedSessionToken(std::string_view token)
{
    return token.size() == kSessionTokenHexLen && IsLowerHex(token);
}

} // namespace gb::security
