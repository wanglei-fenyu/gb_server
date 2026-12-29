module;
#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <cctype>
#include <random>

#include <asio.hpp>
#include <asio/error.hpp>
module gb.base.trace;
import gb.base.security;

namespace gb::trace
{

namespace
{

thread_local std::string t_current;

std::string ToLowerAscii(std::string_view s)
{
    std::string out;
    out.reserve(s.size());
    for (char c : s)
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    return out;
}

} // namespace

std::string Generate()
{
    std::string hex = gb::security::RandomHex(16);
    if (hex.size() == kTraceIdLength)
        return hex;

    // 随机源异常时的兜底：仍保证格式合法（不返回空串）
    static constexpr const char* kDigits = "0123456789abcdef";
    std::random_device rd;
    std::string out;
    out.reserve(kTraceIdLength);
    for (std::size_t i = 0; i < kTraceIdLength; ++i)
        out.push_back(kDigits[rd() & 0x0F]);
    return out;
}

bool IsValid(std::string_view id)
{
    if (id.size() < 16 || id.size() > kTraceIdLength)
        return false;
    for (char c : id)
    {
        const unsigned char uc = static_cast<unsigned char>(c);
        if (!std::isxdigit(uc))
            return false;
    }
    return true;
}

std::string NormalizeOrGenerate(std::string_view incoming)
{
    if (IsValid(incoming))
        return ToLowerAscii(incoming);
    return Generate();
}

const std::string& Current()
{
    return t_current;
}

bool HasCurrent()
{
    return !t_current.empty();
}

void SetCurrent(std::string id)
{
    t_current = std::move(id);
}

void Clear()
{
    t_current.clear();
}

ScopedTrace::ScopedTrace(const std::string& id) : previous_(std::move(t_current))
{
    t_current = id;
}

ScopedTrace::ScopedTrace(std::string&& id) : previous_(std::move(t_current))
{
    t_current = std::move(id);
}

ScopedTrace::~ScopedTrace()
{
    t_current = std::move(previous_);
}

ScopedTraceOptional::ScopedTraceOptional(std::string id) : active_(!id.empty())
{
    if (active_)
    {
        previous_ = std::move(t_current);
        t_current = std::move(id);
    }
}

ScopedTraceOptional::~ScopedTraceOptional()
{
    if (active_)
        t_current = std::move(previous_);
}

} // namespace gb::trace
