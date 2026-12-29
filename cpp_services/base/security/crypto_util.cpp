module;
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <array>
#include <cstdio>

#include <asio.hpp>
#include <asio/error.hpp>
module gb.base.security;

namespace gb::security
{

namespace
{

constexpr char kHexDigits[] = "0123456789abcdef";

std::string ToHex(const uint8_t* data, size_t len)
{
    std::string out;
    out.resize(len * 2);
    for (size_t i = 0; i < len; ++i)
    {
        out[i * 2]     = kHexDigits[data[i] >> 4];
        out[i * 2 + 1] = kHexDigits[data[i] & 0x0F];
    }
    return out;
}

} // namespace

bool RandomBytes(uint8_t* out, size_t len)
{
    if (len == 0)
        return true;
    if (out == nullptr || len > static_cast<size_t>(INT32_MAX))
        return false;
    return RAND_bytes(out, static_cast<int>(len)) == 1;
}

std::string RandomHex(size_t bytes)
{
    if (bytes == 0 || bytes > 4096)
        return {};
    std::string buf(bytes, '\0');
    if (!RandomBytes(reinterpret_cast<uint8_t*>(buf.data()), bytes))
        return {};
    return ToHex(reinterpret_cast<const uint8_t*>(buf.data()), bytes);
}

std::string Sha256Hex(std::string_view data)
{
    std::array<uint8_t, EVP_MAX_MD_SIZE> digest{};
    unsigned int                         digest_len = 0;
    if (EVP_Digest(data.data(), data.size(), digest.data(), &digest_len, EVP_sha256(), nullptr) != 1)
        return {};
    return ToHex(digest.data(), digest_len);
}

bool ConstantTimeEquals(std::string_view a, std::string_view b)
{
    if (a.size() != b.size())
        return false;
    if (a.empty())
        return true;
    return CRYPTO_memcmp(a.data(), b.data(), a.size()) == 0;
}

bool IsLowerHex(std::string_view s)
{
    for (char c : s)
    {
        const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        if (!ok)
            return false;
    }
    return true;
}

} // namespace gb::security
