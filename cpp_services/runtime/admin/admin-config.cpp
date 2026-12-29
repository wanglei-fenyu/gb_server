module;
#include <source_location>
#include <string>

#include <cstdint>
#include <cstddef>
#include <asio.hpp>
#include <asio/error.hpp>
#include <atomic>
#include <functional>
#include <memory>
#include <string_view>
#include <utility>
module gb.runtime.admin;
import gb.base.config;
import gb.base.log;
import gb.base.misc;
namespace gb::ops
{

namespace
{

constexpr std::size_t kMinAdminTokenLength = 16;

bool Fail(std::string& err, const std::string& message)
{
    err = message;
    gb::log::Error(std::source_location::current(), "[Config] {}", err);
    return false;
}

} // namespace

bool LoadAdminConfig(int app_type,
                     AdminEndpointConfig& out,
                     std::string& err)
{
    out = AdminEndpointConfig{};

    auto* loader = gb::config::ConfigLoader::Instance();
    if (!loader->Load(err))
        return Fail(err, err);

    std::string ip;
    uint16_t    port = 0;
    if (!loader->GetEndpoint(app_type, gb::config::EndpointKind::Admin,
                             loader->InstanceId(), ip, port, err))
    {
        // 该服务类型没有 admin 基准端口，或该实例号未登记：功能关闭（不视为配置错误）
        if (err.find("未找到端点") != std::string::npos)
        {
            err.clear();
            out.enabled = false;
            return true;
        }
        return Fail(err, err);
    }

    if (std::string(strutil::trim_view(ip)).empty())
        return Fail(err, "config.yml: bind_ip 为空（admin 端点已启用）");
    if (port == 0)
        return Fail(err, "config.yml: admin 端口非法");

    std::string raw_token;
    if (!loader->GetString("admin.token", raw_token, err))
        return Fail(err, err);

    // ${KEY} 已在加载阶段展开；这里再走一次 ResolveSecret 以支持 file:PATH secrets 通道
    // 以及兼容历史 env:VAR 写法（两者都由 ConfigLoader 的 env 表解析）。
    std::string token;
    std::string resolve_err;
    if (!gb::config::ResolveSecret(raw_token, token, resolve_err))
        return Fail(err, "config.yml: admin.token: " + resolve_err);

    if (token.size() < kMinAdminTokenLength)
        return Fail(err, "config.yml: admin.token 长度不足（至少 " +
                             std::to_string(kMinAdminTokenLength) + " 个字符）");

    out.enabled = true;
    // admin 与管理面一样按 bind_ip 监听；端点表的 ip 是对外宣告地址，不能拿来 bind。
    out.ip      = loader->BindIp();
    out.port    = port;
    out.token   = token;
    return true;
}

} // namespace gb::ops
