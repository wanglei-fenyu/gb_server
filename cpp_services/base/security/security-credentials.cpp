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

bool ValidateUsername(std::string_view username, std::string& err)
{
    if (username.size() < kUsernameMinLen || username.size() > kUsernameMaxLen)
    {
        err = "invalid username";
        return false;
    }
    for (char c : username)
    {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                        c == '_';
        if (!ok)
        {
            err = "invalid username";
            return false;
        }
    }
    return true;
}

bool ValidatePassword(std::string_view password, std::string& err)
{
    if (password.size() < kPasswordMinLen || password.size() > kPasswordMaxLen)
    {
        err = "invalid password";
        return false;
    }
    for (char c : password)
    {
        const unsigned char uc = static_cast<unsigned char>(c);
        if (uc < 0x20 || uc == 0x7F)
        {
            err = "invalid password";
            return false;
        }
    }
    return true;
}

} // namespace gb::security
