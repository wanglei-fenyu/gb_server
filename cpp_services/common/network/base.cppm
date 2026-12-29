// ============================================================================
// gb.net.base — gb_net/gb_script 头文件合并模块（S5）
// 源：network/asio_def.h, misc/endpoint_help.h
// ============================================================================
module;
#ifdef USE_STANDALONE_ASIO
#    include <functional>
#    include <asio.hpp>
#    include <asio/ssl.hpp>
#else
#    include <boost/asio.hpp>
#    include <boost/asio/ssl.hpp>
#    include <boost/bind.hpp>
#endif
#include <cstdint>
#include <string>
#include <string.h>

export module gb.net.base;
export import gb.base.define;
export {
// ============================================================================
// common/network/asio_def.h — asio / boost.asio 适配层（S2 从 define.h 迁出）
//
// define.h 不再承担第三方 asio 头与别名的引入职责；只有真正使用 asio 类型的
// 翻译单元/头文件显式包含本文件。命名与别名与原 define.h 保持一致，
// 消费方源码无需改动。
// ============================================================================

#ifdef USE_STANDALONE_ASIO
namespace Asio = asio;
namespace ec   = asio;
#else
namespace Asio = boost::asio;
namespace ec   = boost::system;
#endif

namespace gb
{

using IoService = Asio::io_context;
using SSLContext = Asio::ssl::context;
using IoServiceStrand = Asio::io_context::strand;
using Socket = Asio::ip::tcp::socket;
using SSLSocket = Asio::ssl::stream<Asio::ip::tcp::socket>;
using Endpoint = Asio::ip::tcp::endpoint;
using Resolver = Asio::ip::tcp::resolver;
using Acceptor = Asio::ip::tcp::acceptor;
using Error_code = ec::error_code;

} // namespace gb

namespace gb
{

	std::string EndpointToString(const Endpoint& endpoint);

	std::string HostOfEndpoint(const Endpoint& endpoint);

	uint32_t PortOfEndpoint(const Endpoint& endpoint);


	// 将服务器地址解析为 endpoint_t，仅选择第一个。
	// @param io_service 是用于解析的 IO 服务。
	// @param host 可以是 IP 或主机名，例如 "127.0.0.1" 或 "baidu.com"。
	// @param svc 可以是端口或服务名称，例如 "21" 或 "ftp"。
	// @param endpoints 是输出参数，如果解析成功，则存储解析的 endpoint_t，但可能为空。
	// @return 如果解析成功，则返回 true。
	// @return 如果解析失败，则返回 false。
    bool ResolveAddress(IoService& io_service, const std::string& host, const std::string& svc, Endpoint* endpoint);

	// 将服务器地址解析为 endpoint_t，仅选择第一个。
	// @param io_service 是用于解析的 IO 服务。
	// @param server address 应为 "host:port" 格式。
	// @param endpoint 是输出参数，如果解析成功，则存储解析的 endpoint_t。
	// @return 如果解析成功，则返回 true。
	// @return 如果解析失败或未找到地址，则返回 false。
    bool ResolveAddress(IoService& io_service, const std::string& address, Endpoint* endpoint);

   } // namespace gb
} // export
