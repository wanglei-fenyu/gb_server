#pragma once
// ============================================================================
// common/network/asio_def.h — asio / boost.asio 适配层（S2 从 define.h 迁出）
//
// define.h 不再承担第三方 asio 头与别名的引入职责；只有真正使用 asio 类型的
// 翻译单元/头文件显式包含本文件。命名与别名与原 define.h 保持一致，
// 消费方源码无需改动。
// ============================================================================

#ifdef USE_STANDALONE_ASIO
#    include <functional>
#    include <asio.hpp>
#    include <asio/ssl.hpp>
namespace Asio = asio;
namespace ec   = asio;
#else
#    include <boost/asio.hpp>
#    include <boost/asio/ssl.hpp>
#    include <boost/bind.hpp>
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
