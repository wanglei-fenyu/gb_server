module;
#include <charconv>
#include <string_view>
#include <vector>

#include <string>
#include <cstddef>
#include <asio.hpp>
#include <asio/error.hpp>
#include <cstdint>
#include <map>
#include <utility>
#include <set>
module gb.contracts;
import gb.base.config;
import gb.base.misc;
namespace gb::nats
{

namespace
{

bool IsReservedToken(std::string_view token)
{
    return token == "broadcast" || token == "group" || token == "all";
}

/// 与 config_loader.h 的 kMaxInstanceId 一致：实例号 1..100。
constexpr int kInstanceMax = 100;

bool IsAllDigits(std::string_view token)
{
    if (token.empty())
        return false;
    for (char c : token)
    {
        if (c < '0' || c > '9')
            return false;
    }
    return true;
}

bool HasIllegalChar(std::string_view token)
{
    for (char c : token)
    {
        if (c == '*' || c == '>' || c == '.' || c == ' ' || c == '\t' ||
            c == '\n' || c == '\r')
            return true;
    }
    return false;
}

bool IsValidSingleToken(std::string_view token, bool allowReserved)
{
    if (token.empty() || HasIllegalChar(token))
        return false;
    // 动作/主题里不允许纯数字段：数字段位是组号、实例号专用的结构位。
    // 服务名同样受此约束（allowReserved 只放行保留词，不放行数字）。
    if (IsAllDigits(token))
        return false;
    if (!allowReserved && IsReservedToken(token))
        return false;
    return true;
}

/// 点分路径校验（动作/主题）。
bool SplitPath(std::string_view path, std::vector<std::string>& out)
{
    out.clear();
    if (path.empty())
        return false;
    size_t start = 0;
    while (true)
    {
        const size_t dot = path.find('.', start);
        const std::string_view token =
            dot == std::string_view::npos ? path.substr(start) : path.substr(start, dot - start);
        if (!IsValidSingleToken(token, false))
            return false;
        out.emplace_back(token);
        if (dot == std::string_view::npos)
            break;
        start = dot + 1;
    }
    return true;
}

bool IsValidService(const std::string& service)
{
    return IsValidSingleToken(service, false);
}

std::string JoinTokens(const std::vector<std::string>& tokens, size_t from, size_t end)
{
    std::string out;
    for (size_t i = from; i < end && i < tokens.size(); ++i)
    {
        if (i > from)
            out.push_back('.');
        out += tokens[i];
    }
    return out;
}

std::string JoinTokens(const std::vector<std::string>& tokens, size_t from)
{
    return JoinTokens(tokens, from, tokens.size());
}

/// 正向十进制整数（拒绝 + - 0 01 等非规范形式）。
bool ParsePositiveInt(std::string_view text, int& out)
{
    if (text.empty())
        return false;
    if (text[0] < '1' || text[0] > '9')
        return false;
    int value = 0;
    const auto* begin = text.data();
    const auto* end   = text.data() + text.size();
    auto [ptr, ec] = std::from_chars(begin, end, value);
    if (ec != std::errc{} || ptr != end || value <= 0)
        return false;
    out = value;
    return true;
}

std::vector<std::string> SplitDots(const std::string& subject)
{
    std::vector<std::string> out;
    size_t start = 0;
    while (true)
    {
        const size_t dot = subject.find('.', start);
        if (dot == std::string::npos)
        {
            out.push_back(subject.substr(start));
            break;
        }
        out.push_back(subject.substr(start, dot - start));
        start = dot + 1;
    }
    return out;
}

} // namespace

bool IsReservedToken(const std::string& token)
{
    return IsReservedToken(std::string_view(token));
}

bool IsValidTokenPath(const std::string& path)
{
    std::vector<std::string> tokens;
    return SplitPath(path, tokens);
}

std::string InstancePrefix(const std::string& service, int group, int instance)
{
    if (!IsValidService(service) || group <= 0 || instance <= 0)
        return {};
    return service + "." + std::to_string(group) + "." + std::to_string(instance);
}

std::string Fixed(const std::string& service, int group, int instance,
                  const std::string& action)
{
    const std::string prefix = InstancePrefix(service, group, instance);
    if (prefix.empty() || !IsValidTokenPath(action))
        return {};
    return prefix + "." + action;
}

std::string Any(const std::string& service, const std::string& action)
{
    // IsValidTokenPath 已拒绝纯数字段，数字段位只能由结构构造器生成。
    if (!IsValidService(service) || !IsValidTokenPath(action))
        return {};
    return service + "." + action;
}

std::string Instance(const std::string& service, const std::string& action, int instance)
{
    if (!IsValidService(service) || !IsValidTokenPath(action) ||
        instance <= 0 || instance > kInstanceMax)
        return {};
    return service + "." + action + "." + std::to_string(instance);
}

std::string ActionSubscribe(const std::string& service, const std::string& action)
{
    if (!IsValidService(service) || !IsValidTokenPath(action))
        return {};
    return service + "." + action + ".*";
}

std::string AllSubscribe(const std::string& service)
{
    if (!IsValidService(service))
        return {};
    return service + ".>";
}

std::string Broadcast(const std::string& service, const std::string& topic)
{
    if (!IsValidService(service) || !IsValidTokenPath(topic))
        return {};
    return service + ".broadcast." + topic;
}

std::string GroupBroadcast(const std::string& service, int group, const std::string& topic)
{
    if (!IsValidService(service) || group <= 0 || !IsValidTokenPath(topic))
        return {};
    return service + "." + std::to_string(group) + ".broadcast." + topic;
}

std::string GroupAllBroadcast(int group, const std::string& topic)
{
    if (group <= 0 || !IsValidTokenPath(topic))
        return {};
    return "group." + std::to_string(group) + ".broadcast." + topic;
}

std::string ScenePlayerOfflineSubject(int group)
{
    return GroupBroadcast("scene", group, "player.offline");
}

std::string ScenePlayerOfflineSubscribeSubject(int group)
{
    if (group > 0)
        return ScenePlayerOfflineSubject(group);
    return "scene.*.broadcast.player.offline";
}

std::string QueueName(const std::string& service)
{
    if (!IsValidService(service))
        return {};
    return service + "-svc";
}

ParsedSubject Parse(const std::string& subject)
{
    ParsedSubject parsed;
    const std::vector<std::string> t = SplitDots(subject);
    if (t.size() < 3)
        return parsed;
    // wire 形态：<cluster>.<svc>...；首段必须是合法集群名（与 config.yml 的 cluster 同规则）。
    std::string cluster_err;
    if (!gb::config::IsValidClusterName(t[0], cluster_err))
        return parsed;

    if (t[1] == "group")
    {
        // <cluster>.group.<group>.broadcast.<topic...>
        int group = 0;
        if (t.size() < 5 || !ParsePositiveInt(t[2], group) || t[3] != "broadcast")
            return parsed;
        std::vector<std::string> topic;
        if (!SplitPath(JoinTokens(t, 4), topic))
            return parsed;
        parsed.kind    = SubjectKind::GroupAllBroadcast;
        parsed.group   = group;
        parsed.action  = JoinTokens(t, 4);
        return parsed;
    }

    if (!IsValidService(t[1]))
        return parsed;

    if (t[2] == "broadcast")
    {
        // <cluster>.<svc>.broadcast.<topic...>
        if (t.size() < 4)
            return parsed;
        std::vector<std::string> topic;
        if (!SplitPath(JoinTokens(t, 3), topic))
            return parsed;
        parsed.kind    = SubjectKind::Broadcast;
        parsed.service = t[1];
        parsed.action  = JoinTokens(t, 3);
        return parsed;
    }

    int group = 0;
    if (ParsePositiveInt(t[2], group))
    {
        // <cluster>.<svc>.<group>.broadcast.<topic...>  或  <cluster>.<svc>.<group>.<instance>.<action...>
        if (t.size() >= 4 && t[3] == "broadcast")
        {
            if (t.size() < 5)
                return parsed;
            std::vector<std::string> topic;
            if (!SplitPath(JoinTokens(t, 4), topic))
                return parsed;
            parsed.kind    = SubjectKind::GroupBroadcast;
            parsed.service = t[1];
            parsed.group   = group;
            parsed.action  = JoinTokens(t, 4);
            return parsed;
        }
        int instance = 0;
        if (t.size() >= 5 && ParsePositiveInt(t[3], instance))
        {
            std::vector<std::string> action;
            if (!SplitPath(JoinTokens(t, 4), action))
                return parsed;
            parsed.kind     = SubjectKind::Fixed;
            parsed.service  = t[1];
            parsed.group    = group;
            parsed.instance = instance;
            parsed.action   = JoinTokens(t, 4);
            return parsed;
        }
        return parsed;
    }

    // <cluster>.<svc>.<action...>.<instance>（定向实例，实例号追加在动作路径之后）
    // 放在 group / broadcast / fixed 分支之后、Any 之前：数字结构段位优先，
    // 只有最后一段是 1..100 的实例号且前面是合法动作路径时才算定向。
    if (t.size() >= 4)
    {
        int instance = 0;
        if (ParsePositiveInt(t.back(), instance) && instance <= kInstanceMax)
        {
            const std::string action = JoinTokens(t, 2, t.size() - 1);
            std::vector<std::string> action_tokens;
            if (SplitPath(action, action_tokens))
            {
                parsed.kind     = SubjectKind::Instance;
                parsed.service  = t[1];
                parsed.instance = instance;
                parsed.action   = action;
                return parsed;
            }
        }
    }

    // <cluster>.<svc>.<action...>（任意实例）
    std::vector<std::string> action;
    if (!SplitPath(JoinTokens(t, 2), action))
        return parsed;
    parsed.kind    = SubjectKind::Any;
    parsed.service = t[1];
    parsed.action  = JoinTokens(t, 2);
    return parsed;
}

} // namespace gb::nats
