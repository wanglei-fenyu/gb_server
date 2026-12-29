module;
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>

#include <asio.hpp>
#include <asio/error.hpp>
module gb.base.security;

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
