module;
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>
#include <cstdlib>
#include <fstream>
#include <iterator>

#include <asio.hpp>
#include <asio/error.hpp>
module gb.base.config;
import gb.base.misc;

namespace gb::config
{

namespace
{

constexpr std::string_view kEnvPrefix  = "env:";
constexpr std::string_view kFilePrefix = "file:";

bool StartsWith(std::string_view s, std::string_view prefix)
{
    return s.size() >= prefix.size() && s.substr(0, prefix.size()) == prefix;
}

bool ReadFileSecret(const std::string& path, std::string& out, std::string& err)
{
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs)
    {
        err = "无法读取密钥文件: " + path;
        return false;
    }
    out.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
    // 仅去掉文件末尾的换行符（Windows 记事本可能写 \r\n）
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r'))
        out.pop_back();
    if (out.empty())
    {
        err = "密钥文件内容为空: " + path;
        return false;
    }
    return true;
}

bool ResolveInternal(std::string_view raw, bool require_non_empty, std::string& out, std::string& err)
{
    out.clear();
    raw = strutil::trim_view(raw);

    if (StartsWith(raw, kEnvPrefix))
    {
        const std::string_view name_view = strutil::trim_view(raw.substr(kEnvPrefix.size()));
        if (name_view.empty())
        {
            err = "env: 后缺少环境变量名";
            return false;
        }
        const std::string name(name_view);
        // 进程 env 优先、.env 兜底，与 config.yml 的 ${KEY} 使用同一张表
        if (!ConfigLoader::Instance()->LookupEnv(name, out) || out.empty())
        {
            err = "环境变量未设置或为空: " + name + "（检查 .env 或同名进程环境变量）";
            return false;
        }
        return true;
    }

    if (StartsWith(raw, kFilePrefix))
    {
        const std::string_view path_view = strutil::trim_view(raw.substr(kFilePrefix.size()));
        if (path_view.empty())
        {
            err = "file: 后缺少文件路径";
            return false;
        }
        return ReadFileSecret(std::string(path_view), out, err);
    }

    out = std::string(raw);
    if (require_non_empty && out.empty())
    {
        err = "配置值为空（密钥/口令不能为空；支持字面量、env:VAR、file:PATH）";
        return false;
    }
    return true;
}

} // namespace

bool ResolveValue(std::string_view raw, std::string& out, std::string& err)
{
    return ResolveInternal(raw, false, out, err);
}

bool ResolveSecret(std::string_view raw, std::string& out, std::string& err)
{
    return ResolveInternal(raw, true, out, err);
}

} // namespace gb::config
