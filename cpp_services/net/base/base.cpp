module;

#include <string>
#include <cstdint>
#include <sstream>
#include <asio.hpp>
#include <asio/error.hpp>
#include <string.h>
module gb.net.base;
import gb.base.define;
import gb.base.log.net;
namespace gb
{

std::string EndpointToString(const Endpoint& endpoint)
{
    std::stringstream ss;
    ss << endpoint;
    return ss.str();
}

std::string HostOfEndpoint(const Endpoint& endpoint)
{
    return endpoint.address().to_string();
}

uint32_t PortOfEndpoint(const Endpoint& endpoint)
{
     return endpoint.port();
}

bool ResolveAddress(IoService& io_service, const std::string& host, const std::string& svc, Endpoint* endpoint)
{
    Resolver   resolver(io_service);
    Error_code ec;

    // 使用 resolve 方法来解析
    auto result = resolver.resolve(host, svc, ec);

    if (ec)
    {
        netlog::warn("resolve address [{}:{}] failed: {}", host, svc, ec.message());
        return false;
    }

    // 获取第一个解析结果并返回
    if (result.begin() != result.end())
    {
        *endpoint = result.begin()->endpoint(); // 获取第一个解析的端点
        return true;
    }

    netlog::warn("No valid endpoints found for [{}:{}].", host, svc);
    return false;
}



bool ResolveAddress(IoService& io_service, const std::string& address, Endpoint* endpoint)
{
    std::string::size_type pos = address.find(':');
    if (pos == std::string::npos)
    {
        netlog::warn("invalid address: {}", address);
        return false;
    }
    
    std::string host = address.substr(0, pos);
    std::string svc = address.substr(pos + 1);
    return ResolveAddress(io_service, host, svc, endpoint);
}

}
