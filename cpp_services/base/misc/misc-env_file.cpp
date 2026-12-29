module;
#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>
#include <fstream>
#include <sstream>

#include <asio.hpp>
#include <asio/error.hpp>
module gb.base.misc;

namespace gb::config
{

namespace
{

bool IsKeyChar(char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '.';
}

bool ValidKey(const std::string& key)
{
    if (key.empty())
        return false;
    for (char c : key)
        if (!IsKeyChar(c))
            return false;
    return true;
}

std::string Trim(const std::string& s)
{
    std::size_t b = 0, e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b])))
        ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1])))
        --e;
    return s.substr(b, e - b);
}

bool ParseLine(const std::string& raw_line, std::size_t line_no, EnvMap& out, std::string& err)
{
    std::string line = raw_line;
    if (!line.empty() && line.back() == '\r')
        line.pop_back();
    const std::string trimmed = Trim(line);
    if (trimmed.empty() || trimmed[0] == '#')
        return true;

    if (trimmed.compare(0, 7, "export ") == 0)
        line = Trim(trimmed.substr(7));
    else
        line = trimmed;

    const std::size_t eq = line.find('=');
    if (eq == std::string::npos)
    {
        err = "第 " + std::to_string(line_no) + " 行缺少 '=': " + trimmed;
        return false;
    }
    const std::string key = Trim(line.substr(0, eq));
    if (!ValidKey(key))
    {
        err = "第 " + std::to_string(line_no) + " 行 KEY 非法: \"" + key + "\"";
        return false;
    }

    std::string value = Trim(line.substr(eq + 1));
    if (!value.empty() && (value.front() == '"' || value.front() == '\''))
    {
        // 带引号：取首个闭合引号之前的内容，引号后允许行尾注释
        const char         quote = value.front();
        const std::size_t  end   = value.find(quote, 1);
        if (end == std::string::npos)
        {
            err = "第 " + std::to_string(line_no) + " 行引号未闭合: " + key;
            return false;
        }
        value = value.substr(1, end - 1);
    }
    else
    {
        // 未加引号：去掉 " #..." 形式的行尾注释
        std::size_t hash = value.find(" #");
        if (hash != std::string::npos)
            value = Trim(value.substr(0, hash));
        if (!value.empty() && value[0] == '#')
            value.clear();
    }

    out[key] = value; // 重复 key 后写覆盖前写（与 dotenv 常规一致）
    return true;
}

} // namespace

bool ParseEnvText(const std::string& text, EnvMap& out, std::string& err)
{
    out.clear();
    std::istringstream iss(text);
    std::string        line;
    std::size_t        line_no = 0;
    while (std::getline(iss, line))
    {
        ++line_no;
        if (!ParseLine(line, line_no, out, err))
        {
            out.clear();
            return false;
        }
    }
    return true;
}

bool ReadEnvFile(const std::string& path, EnvMap& out, std::string& err)
{
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs)
    {
        err = "无法读取 .env 文件: " + path;
        return false;
    }
    std::ostringstream ss;
    ss << ifs.rdbuf();
    if (!ParseEnvText(ss.str(), out, err))
    {
        err = path + ": " + err;
        return false;
    }
    return true;
}

} // namespace gb::config
