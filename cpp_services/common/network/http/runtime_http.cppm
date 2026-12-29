// ============================================================================
// gb.runtime.http — 头文件合并模块（S7）
// 源：common/network/http/http_coro.h, common/network/http/client_http.hpp, common/network/http/client_https.hpp, common/network/http/register_http.h
// ============================================================================
module;
#include <async_simple/coro/Lazy.h>
#include <sol/sol.hpp>
#include <lua.hpp>
#include <atomic>
#include <coroutine>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <limits>
#include <mutex>
#include <random>
#include <unordered_set>
#include <vector>
#include <asio.hpp>
#include <asio/steady_timer.hpp>
#include <string_view>
#include <asio/ssl.hpp>
#include <cstdint>
#include <cstdlib>
#include <unordered_map>

export module gb.runtime.http;
export import gb.base.log;
export import gb.base.trace;
export import gb.contracts;
export import gb.net.base;
export import gb.net.http;
export import gb.runtime.network;
export import gb.runtime.worker;
export import gb.script.core;
export {
namespace gb {namespace http
{

namespace detail
{

template <typename T>
class HttpAwaitState
{
public:
    void Bind(std::coroutine_handle<> handle, WorkerExecutor exec)
    {
        handle_   = handle;
        executor_ = std::move(exec);
    }

    void Complete(std::shared_ptr<T> response, const std::error_code &ec)
    {
        response_ = std::move(response);
        ec_       = ec;
        NotifyCompleted();
    }

    bool FinishSuspend()
    {
        suspend_finished_.store(true, std::memory_order_release);
        return completed_.load(std::memory_order_acquire);
    }

    std::shared_ptr<T> TakeResponse()
    {
        return std::move(response_);
    }

    std::error_code TakeError()
    {
        return ec_;
    }

private:
    void NotifyCompleted()
    {
        if (completed_.exchange(true, std::memory_order_acq_rel))
            return;
        if (suspend_finished_.load(std::memory_order_acquire))
        {
            auto h = handle_;
            executor_.schedule([h]() { h.resume(); });
        }
    }

private:
    std::shared_ptr<T>  response_{};
    std::error_code          ec_{};
    std::coroutine_handle<> handle_{};
    WorkerExecutor      executor_;
    std::atomic<bool>   suspend_finished_{false};
    std::atomic<bool>   completed_{false};
};

template <typename T>
struct HttpCallAwaiter
{
public:
    using state_type = detail::HttpAwaitState<T>;
    using binder_type = std::function<void(const std::shared_ptr<state_type> &)>;

public:
    explicit HttpCallAwaiter(binder_type binder) :
        state_(std::make_shared<state_type>()), binder_(std::move(binder))
    {
    }

public:
    bool await_ready() noexcept { return false; }

    bool await_suspend(std::coroutine_handle<> handle)
    {
        state_->Bind(handle, WorkerExecutor::Current(true));
        binder_(state_);
        return !state_->FinishSuspend();
    }

    std::shared_ptr<T> await_resume() { return state_->TakeResponse(); }

    std::error_code await_error() { return state_->TakeError(); }

private:
    std::shared_ptr<state_type> state_;
    binder_type                 binder_;
};

} // namespace detail

} // namespace http

}

// Ported from Simple-Web-Server (https://github.com/eidheim/Simple-Web-Server)
// MIT License - Copyright (c) 2014-2018 Ole Christian Eidheim


#ifdef USE_STANDALONE_ASIO
namespace gb::http {
  using error_code = std::error_code;
  using errc = std::errc;
  using system_error = std::system_error;
  namespace make_error_code = std;
} // namespace gb::http
#else
namespace gb::http {
  namespace asio = boost::asio;
  using error_code = boost::system::error_code;
  namespace errc = boost::system::errc;
  using system_error = boost::system::system_error;
  namespace make_error_code = boost::system::errc;
} // namespace gb::http
#endif

#if __cplusplus > 201402L || (defined(_MSC_VER) && _MSC_VER >= 1910)
namespace gb::http {
  using string_view = std::string_view;
}
#elif !defined(USE_STANDALONE_ASIO)
namespace gb::http {
  using string_view = boost::string_ref;
}
#else
namespace gb::http {
  using string_view = const std::string &;
}
#endif

namespace gb::http {
  template <class socket_type>
  class Client;

  template <class socket_type>
  class ClientBase {
  public:
    class Content : public std::istream {
      friend class ClientBase<socket_type>;

    public:
      std::size_t size() noexcept {
        return streambuf.size();
      }
      /// 便捷函数，返回 std::string。流缓冲区将被消耗。
      std::string string() noexcept {
        try {
          std::string str;
          auto size = streambuf.size();
          str.resize(size);
          read(&str[0], static_cast<std::streamsize>(size));
          return str;
        }
        catch(...) {
          return std::string();
        }
      }

    private:
      asio::streambuf &streambuf;
      Content(asio::streambuf &streambuf) noexcept : std::istream(&streambuf), streambuf(streambuf) {}
    };

    class Response {
      friend class ClientBase<socket_type>;
      friend class Client<socket_type>;

      asio::streambuf streambuf;

      Response(std::size_t max_response_streambuf_size) noexcept : streambuf(max_response_streambuf_size), content(streambuf) {}

    public:
      std::string http_version, status_code;

      Content content;

      CaseInsensitiveMultimap header;
    };

    class Config {
      friend class ClientBase<socket_type>;

    private:
      Config() noexcept {}

    public:
      /// 设置请求超时时间（秒）。默认值：0（无超时）。
      long timeout = 0;
      /// 设置连接超时时间（秒）。默认值：0（改用 Config::timeout）。
      long timeout_connect = 0;
      /// 响应流缓冲区的最大大小。默认为架构最大值。
      /// 达到该限制将返回 message_size 错误码。
      std::size_t max_response_streambuf_size = std::numeric_limits<std::size_t>::max();
      /// 设置代理服务器（server:port）
      std::string proxy_server;
    };

  protected:
    class Connection : public std::enable_shared_from_this<Connection> {
    public:
      template <typename... Args>
      Connection(std::shared_ptr<ScopeRunner> handler_runner, long timeout, Args &&... args) noexcept
          : handler_runner(std::move(handler_runner)), timeout(timeout), socket(new socket_type(std::forward<Args>(args)...)) {}

      std::shared_ptr<ScopeRunner> handler_runner;
      long timeout;

      std::unique_ptr<socket_type> socket; // Socket 必须用 unique_ptr，因为 asio::ssl::stream<asio::ip::tcp::socket> 不可移动
      bool in_use = false;
      bool attempt_reconnect = true;

      std::unique_ptr<asio::steady_timer> timer;

      void set_timeout(long seconds = 0) noexcept {
        if(seconds == 0)
          seconds = timeout;
        if(seconds == 0) {
          timer = nullptr;
          return;
        }
        auto &io_context = static_cast<asio::io_context &>(asio::query(socket->get_executor(), asio::execution::context));
        timer = std::unique_ptr<asio::steady_timer>(new asio::steady_timer(io_context));
        timer->expires_after(std::chrono::seconds(seconds));
        auto self = this->shared_from_this();
        timer->async_wait([self](const error_code &ec) {
          if(!ec) {
            error_code ec;
            self->socket->lowest_layer().cancel(ec);
          }
        });
      }

      void cancel_timeout() noexcept {
        if(timer) {
          timer->cancel();
        }
      }
    };

    class Session {
    public:
      Session(std::size_t max_response_streambuf_size, std::shared_ptr<Connection> connection, std::unique_ptr<asio::streambuf> request_streambuf) noexcept
          : connection(std::move(connection)), request_streambuf(std::move(request_streambuf)), response(new Response(max_response_streambuf_size)) {}

      std::shared_ptr<Connection> connection;
      std::unique_ptr<asio::streambuf> request_streambuf;
      std::shared_ptr<Response> response;
      std::function<void(const std::shared_ptr<Connection> &, const error_code &)> callback;
    };

  public:
    /// 调用 request 前设置
    Config config;

    /// 如果你有自己的 asio::io_context，在调用 request() 前把指针存到这里。
    /// 使用异步请求时，io_context 的运行由程序员负责。
    std::shared_ptr<asio::io_context> io_context;

    /// 便捷函数，执行同步请求。io_context 在此函数内部运行。
    /// 如果 io_context 还要用于其他任务，请改用异步请求函数。
    /// 不要与异步请求函数并发使用。
    std::shared_ptr<Response> request(const std::string &method, const std::string &path = std::string("/"),
                                      string_view content = "", const CaseInsensitiveMultimap &header = CaseInsensitiveMultimap()) {
      std::shared_ptr<Response> response;
      error_code ec;
      request(method, path, content, header, [&response, &ec](std::shared_ptr<Response> response_, const error_code &ec_) {
        response = response_;
        ec = ec_;
      });

      {
        std::unique_lock<std::mutex> lock(concurrent_synchronous_requests_mutex);
        ++concurrent_synchronous_requests;
      }
      io_context->run();
      {
        std::unique_lock<std::mutex> lock(concurrent_synchronous_requests_mutex);
        --concurrent_synchronous_requests;
        if(!concurrent_synchronous_requests)
          io_context->restart();
      }

      if(ec)
        throw system_error(ec);

      return response;
    }

    /// 便捷函数，执行同步请求。io_context 在此函数内部运行。
    /// 如果 io_context 还要用于其他任务，请改用异步请求函数。
    /// 不要与异步请求函数并发使用。
    std::shared_ptr<Response> request(const std::string &method, const std::string &path, std::istream &content,
                                      const CaseInsensitiveMultimap &header = CaseInsensitiveMultimap()) {
      std::shared_ptr<Response> response;
      error_code ec;
      request(method, path, content, header, [&response, &ec](std::shared_ptr<Response> response_, const error_code &ec_) {
        response = response_;
        ec = ec_;
      });

      {
        std::unique_lock<std::mutex> lock(concurrent_synchronous_requests_mutex);
        ++concurrent_synchronous_requests;
      }
      io_context->run();
      {
        std::unique_lock<std::mutex> lock(concurrent_synchronous_requests_mutex);
        --concurrent_synchronous_requests;
        if(!concurrent_synchronous_requests)
          io_context->restart();
      }

      if(ec)
        throw system_error(ec);

      return response;
    }

    /// 异步请求，需要设置和/或运行 Client 的 io_context。
    /// 不要与同步请求函数并发使用。
    void request(const std::string &method, const std::string &path, string_view content, const CaseInsensitiveMultimap &header,
                 std::function<void(std::shared_ptr<Response>, const error_code &)> &&request_callback_) {
      auto session = std::make_shared<Session>(config.max_response_streambuf_size, get_connection(), create_request_header(method, path, header));
      auto response = session->response;
      auto request_callback = std::make_shared<std::function<void(std::shared_ptr<Response>, const error_code &)>>(std::move(request_callback_));
      session->callback = [this, response, request_callback](const std::shared_ptr<Connection> &connection, const error_code &ec) {
        {
          std::unique_lock<std::mutex> lock(this->connections_mutex);
          connection->in_use = false;

          // 清理未使用的连接，但保留一个用于 HTTP 持久连接：
          std::size_t unused_connections = 0;
          for(auto it = this->connections.begin(); it != this->connections.end();) {
            if(ec && connection == *it)
              it = this->connections.erase(it);
            else if((*it)->in_use)
              ++it;
            else {
              ++unused_connections;
              if(unused_connections > 1)
                it = this->connections.erase(it);
              else
                ++it;
            }
          }
        }

        if(*request_callback)
          (*request_callback)(response, ec);
      };

      std::ostream write_stream(session->request_streambuf.get());
      if(content.size() > 0) {
        auto header_it = header.find("Content-Length");
        if(header_it == header.end()) {
          header_it = header.find("Transfer-Encoding");
          if(header_it == header.end() || header_it->second != "chunked")
            write_stream << "Content-Length: " << content.size() << "\r\n";
        }
      }
      write_stream << "\r\n"
                   << content;

      connect(session);
    }

    /// 异步请求，需要设置和/或运行 Client 的 io_context。
    /// 不要与同步请求函数并发使用。
    void request(const std::string &method, const std::string &path, string_view content,
                 std::function<void(std::shared_ptr<Response>, const error_code &)> &&request_callback) {
      request(method, path, content, CaseInsensitiveMultimap(), std::move(request_callback));
    }

    /// 异步请求，需要设置和/或运行 Client 的 io_context。
    void request(const std::string &method, const std::string &path,
                 std::function<void(std::shared_ptr<Response>, const error_code &)> &&request_callback) {
      request(method, path, std::string(), CaseInsensitiveMultimap(), std::move(request_callback));
    }

    /// 异步请求，需要设置和/或运行 Client 的 io_context。
    void request(const std::string &method, std::function<void(std::shared_ptr<Response>, const error_code &)> &&request_callback) {
      request(method, std::string("/"), std::string(), CaseInsensitiveMultimap(), std::move(request_callback));
    }

    /// 异步请求，需要设置和/或运行 Client 的 io_context。
    void request(const std::string &method, const std::string &path, std::istream &content, const CaseInsensitiveMultimap &header,
                 std::function<void(std::shared_ptr<Response>, const error_code &)> &&request_callback_) {
      auto session = std::make_shared<Session>(config.max_response_streambuf_size, get_connection(), create_request_header(method, path, header));
      auto response = session->response;
      auto request_callback = std::make_shared<std::function<void(std::shared_ptr<Response>, const error_code &)>>(std::move(request_callback_));
      session->callback = [this, response, request_callback](const std::shared_ptr<Connection> &connection, const error_code &ec) {
        {
          std::unique_lock<std::mutex> lock(this->connections_mutex);
          connection->in_use = false;

          // 清理未使用的连接，但保留一个用于 HTTP 持久连接：
          std::size_t unused_connections = 0;
          for(auto it = this->connections.begin(); it != this->connections.end();) {
            if(ec && connection == *it)
              it = this->connections.erase(it);
            else if((*it)->in_use)
              ++it;
            else {
              ++unused_connections;
              if(unused_connections > 1)
                it = this->connections.erase(it);
              else
                ++it;
            }
          }
        }

        if(*request_callback)
          (*request_callback)(response, ec);
      };

      content.seekg(0, std::ios::end);
      auto content_length = content.tellg();
      content.seekg(0, std::ios::beg);
      std::ostream write_stream(session->request_streambuf.get());
      if(content_length > 0) {
        auto header_it = header.find("Content-Length");
        if(header_it == header.end()) {
          header_it = header.find("Transfer-Encoding");
          if(header_it == header.end() || header_it->second != "chunked")
            write_stream << "Content-Length: " << content_length << "\r\n";
        }
      }
      write_stream << "\r\n";
      if(content_length > 0)
        write_stream << content.rdbuf();

      connect(session);
    }

    /// 异步请求，需要设置和/或运行 Client 的 io_context。
    void request(const std::string &method, const std::string &path, std::istream &content,
                 std::function<void(std::shared_ptr<Response>, const error_code &)> &&request_callback) {
      request(method, path, content, CaseInsensitiveMultimap(), std::move(request_callback));
    }

    /// 关闭连接
    void stop() noexcept {
      std::unique_lock<std::mutex> lock(connections_mutex);
      for(auto it = connections.begin(); it != connections.end();) {
        error_code ec;
        (*it)->socket->lowest_layer().cancel(ec);
        it = connections.erase(it);
      }
    }

    virtual ~ClientBase() noexcept {
      handler_runner->stop();
      stop();
    }

  protected:
    bool internal_io_context = false;

    std::string host;
    unsigned short port;
    unsigned short default_port;

    std::string query_host;
    std::string query_service;

    std::unordered_set<std::shared_ptr<Connection>> connections;
    std::mutex connections_mutex;

    std::shared_ptr<ScopeRunner> handler_runner;

    std::size_t concurrent_synchronous_requests = 0;
    std::mutex concurrent_synchronous_requests_mutex;

    ClientBase(const std::string &host_port, unsigned short default_port) noexcept : default_port(default_port), handler_runner(new ScopeRunner()) {
      auto parsed_host_port = parse_host_port(host_port, default_port);
      host = parsed_host_port.first;
      port = parsed_host_port.second;
    }

    std::shared_ptr<Connection> get_connection() noexcept {
      std::shared_ptr<Connection> connection;
      std::unique_lock<std::mutex> lock(connections_mutex);

      if(!io_context) {
        io_context = std::make_shared<asio::io_context>();
        internal_io_context = true;
      }

      for(auto it = connections.begin(); it != connections.end(); ++it) {
        if(!(*it)->in_use && !connection) {
          connection = *it;
          break;
        }
      }
      if(!connection) {
        connection = create_connection();
        connections.emplace(connection);
      }
      connection->attempt_reconnect = true;
      connection->in_use = true;

      if(query_host.empty()) {
        if(config.proxy_server.empty())
          query_host = host, query_service = std::to_string(port);
        else {
          auto proxy_host_port = parse_host_port(config.proxy_server, 8080);
          query_host = proxy_host_port.first, query_service = std::to_string(proxy_host_port.second);
        }
      }

      return connection;
    }

    virtual std::shared_ptr<Connection> create_connection() noexcept = 0;
    virtual void connect(const std::shared_ptr<Session> &) = 0;

    std::unique_ptr<asio::streambuf> create_request_header(const std::string &method, const std::string &path, const CaseInsensitiveMultimap &header) const {
      auto corrected_path = path;
      if(corrected_path == "")
        corrected_path = "/";
      if(!config.proxy_server.empty() && std::is_same<socket_type, asio::ip::tcp::socket>::value)
        corrected_path = "http://" + host + ':' + std::to_string(port) + corrected_path;

      std::unique_ptr<asio::streambuf> streambuf(new asio::streambuf());
      std::ostream write_stream(streambuf.get());
      write_stream << method << " " << corrected_path << " HTTP/1.1\r\n";
      write_stream << "Host: " << host;
      if(port != default_port)
        write_stream << ':' << std::to_string(port);
      write_stream << "\r\n";
      bool has_trace_header = false;
      for(auto &h : header) {
        if(case_insensitive_equal(h.first, gb::trace::kHeaderName))
          has_trace_header = true;
        write_stream << h.first << ": " << h.second << "\r\n";
      }
      // 调用方未显式指定 X-Trace-Id 时，自动附带当前 trace 上下文（跨服务串联）
      if(!has_trace_header && gb::trace::HasCurrent())
        write_stream << gb::trace::kHeaderName << ": " << gb::trace::Current() << "\r\n";
      return streambuf;
    }

    std::pair<std::string, unsigned short> parse_host_port(const std::string &host_port, unsigned short default_port) const noexcept {
      std::pair<std::string, unsigned short> parsed_host_port;
      std::size_t host_end = host_port.find(':');
      if(host_end == std::string::npos) {
        parsed_host_port.first = host_port;
        parsed_host_port.second = default_port;
      }
      else {
        parsed_host_port.first = host_port.substr(0, host_end);
        parsed_host_port.second = static_cast<unsigned short>(stoul(host_port.substr(host_end + 1)));
      }
      return parsed_host_port;
    }

    void write(const std::shared_ptr<Session> &session) {
      session->connection->set_timeout();
      asio::async_write(*session->connection->socket, session->request_streambuf->data(), [this, session](const error_code &ec, std::size_t /*bytes_transferred*/) {
        session->connection->cancel_timeout();
        auto lock = session->connection->handler_runner->continue_lock();
        if(!lock)
          return;
        if(!ec)
          this->read(session);
        else
          session->callback(session->connection, ec);
      });
    }

    void read(const std::shared_ptr<Session> &session) {
      session->connection->set_timeout();
      asio::async_read_until(*session->connection->socket, session->response->streambuf, "\r\n\r\n", [this, session](const error_code &ec, std::size_t bytes_transferred) {
        session->connection->cancel_timeout();
        auto lock = session->connection->handler_runner->continue_lock();
        if(!lock)
          return;
        if((!ec || ec == asio::error::not_found) && session->response->streambuf.size() == session->response->streambuf.max_size()) {
          session->callback(session->connection, make_error_code::make_error_code(errc::message_size));
          return;
        }
        if(!ec) {
          session->connection->attempt_reconnect = true;
          std::size_t num_additional_bytes = session->response->streambuf.size() - bytes_transferred;

          if(!ResponseMessage::parse(session->response->content, session->response->http_version, session->response->status_code, session->response->header)) {
            session->callback(session->connection, make_error_code::make_error_code(errc::protocol_error));
            return;
          }

          auto header_it = session->response->header.find("Content-Length");
          if(header_it != session->response->header.end()) {
            auto content_length = stoull(header_it->second);
            if(content_length > num_additional_bytes) {
              session->connection->set_timeout();
              asio::async_read(*session->connection->socket, session->response->streambuf, asio::transfer_exactly(content_length - num_additional_bytes), [session](const error_code &ec, std::size_t /*bytes_transferred*/) {
                session->connection->cancel_timeout();
                auto lock = session->connection->handler_runner->continue_lock();
                if(!lock)
                  return;
                if(!ec) {
                  if(session->response->streambuf.size() == session->response->streambuf.max_size()) {
                    session->callback(session->connection, make_error_code::make_error_code(errc::message_size));
                    return;
                  }
                  session->callback(session->connection, ec);
                }
                else
                  session->callback(session->connection, ec);
              });
            }
            else
              session->callback(session->connection, ec);
          }
          else if((header_it = session->response->header.find("Transfer-Encoding")) != session->response->header.end() && header_it->second == "chunked") {
            auto chunks_streambuf = std::make_shared<asio::streambuf>(this->config.max_response_streambuf_size);
            this->read_chunked_transfer_encoded(session, chunks_streambuf);
          }
          else if(session->response->http_version < "1.1" || ((header_it = session->response->header.find("Session")) != session->response->header.end() && header_it->second == "close")) {
            session->connection->set_timeout();
            asio::async_read(*session->connection->socket, session->response->streambuf, [session](const error_code &ec, std::size_t /*bytes_transferred*/) {
              session->connection->cancel_timeout();
              auto lock = session->connection->handler_runner->continue_lock();
              if(!lock)
                return;
              if(!ec) {
                if(session->response->streambuf.size() == session->response->streambuf.max_size()) {
                  session->callback(session->connection, make_error_code::make_error_code(errc::message_size));
                  return;
                }
                session->callback(session->connection, ec);
              }
              else
                session->callback(session->connection, ec == asio::error::eof ? error_code() : ec);
            });
          }
          else
            session->callback(session->connection, ec);
        }
        else {
          if(session->connection->attempt_reconnect && ec != asio::error::operation_aborted) {
            std::unique_lock<std::mutex> lock(connections_mutex);
            auto it = connections.find(session->connection);
            if(it != connections.end()) {
              connections.erase(it);
              session->connection = create_connection();
              session->connection->attempt_reconnect = false;
              session->connection->in_use = true;
              connections.emplace(session->connection);
              lock.unlock();
              this->connect(session);
            }
            else {
              lock.unlock();
              session->callback(session->connection, ec);
            }
          }
          else
            session->callback(session->connection, ec);
        }
      });
    }

    void read_chunked_transfer_encoded(const std::shared_ptr<Session> &session, const std::shared_ptr<asio::streambuf> &chunks_streambuf) {
      session->connection->set_timeout();
      asio::async_read_until(*session->connection->socket, session->response->streambuf, "\r\n", [this, session, chunks_streambuf](const error_code &ec, size_t bytes_transferred) {
        session->connection->cancel_timeout();
        auto lock = session->connection->handler_runner->continue_lock();
        if(!lock)
          return;
        if((!ec || ec == asio::error::not_found) && session->response->streambuf.size() == session->response->streambuf.max_size()) {
          session->callback(session->connection, make_error_code::make_error_code(errc::message_size));
          return;
        }
        if(!ec) {
          std::string line;
          getline(session->response->content, line);
          bytes_transferred -= line.size() + 1;
          line.pop_back();
          unsigned long length = 0;
          try {
            length = stoul(line, 0, 16);
          }
          catch(...) {
            session->callback(session->connection, make_error_code::make_error_code(errc::protocol_error));
            return;
          }

          auto num_additional_bytes = session->response->streambuf.size() - bytes_transferred;

          if((2 + length) > num_additional_bytes) {
            session->connection->set_timeout();
            asio::async_read(*session->connection->socket, session->response->streambuf, asio::transfer_exactly(2 + length - num_additional_bytes), [this, session, chunks_streambuf, length](const error_code &ec, size_t /*bytes_transferred*/) {
              session->connection->cancel_timeout();
              auto lock = session->connection->handler_runner->continue_lock();
              if(!lock)
                return;
              if(!ec) {
                if(session->response->streambuf.size() == session->response->streambuf.max_size()) {
                  session->callback(session->connection, make_error_code::make_error_code(errc::message_size));
                  return;
                }
                this->read_chunked_transfer_encoded_chunk(session, chunks_streambuf, length);
              }
              else
                session->callback(session->connection, ec);
            });
          }
          else
            this->read_chunked_transfer_encoded_chunk(session, chunks_streambuf, length);
        }
        else
          session->callback(session->connection, ec);
      });
    }

    void read_chunked_transfer_encoded_chunk(const std::shared_ptr<Session> &session, const std::shared_ptr<asio::streambuf> &chunks_streambuf, unsigned long length) {
      std::ostream tmp_stream(chunks_streambuf.get());
      if(length > 0) {
        std::unique_ptr<char[]> buffer(new char[length]);
        session->response->content.read(buffer.get(), static_cast<std::streamsize>(length));
        tmp_stream.write(buffer.get(), static_cast<std::streamsize>(length));
        if(chunks_streambuf->size() == chunks_streambuf->max_size()) {
          session->callback(session->connection, make_error_code::make_error_code(errc::message_size));
          return;
        }
      }

      // 移除 "\r\n"
      session->response->content.get();
      session->response->content.get();

      if(length > 0)
        read_chunked_transfer_encoded(session, chunks_streambuf);
      else {
        if(chunks_streambuf->size() > 0) {
          std::ostream ostream(&session->response->streambuf);
          ostream << chunks_streambuf.get();
        }
        error_code ec;
        session->callback(session->connection, ec);
      }
    }
  };

  template <class socket_type>
  class Client : public ClientBase<socket_type> {};

  using HTTP = asio::ip::tcp::socket;

  template <>
  class Client<HTTP> : public ClientBase<HTTP> {
  public:
    Client(const std::string &server_port_path) noexcept : ClientBase<HTTP>::ClientBase(server_port_path, 80) {}

    /// 协程风格的异步 HTTP 请求。
    /// 用法：auto resp = co_await client.CoRequest("GET", "/api/path");
    async_simple::coro::Lazy<std::shared_ptr<Response>>
    CoRequest(const std::string &method, const std::string &path = std::string("/"),
              string_view content = "",
              const CaseInsensitiveMultimap &header = CaseInsensitiveMultimap())
    {
      co_return co_await http::detail::HttpCallAwaiter<Response>{
        [this, method, path, content, header](const std::shared_ptr<http::detail::HttpAwaitState<Response>> &state) {
          this->request(method, path, content, header,
            [state](std::shared_ptr<Response> response, const std::error_code &ec) {
              state->Complete(std::move(response), ec);
            });
        }};
    }

  protected:
    std::shared_ptr<Connection> create_connection() noexcept override {
      return std::make_shared<Connection>(handler_runner, config.timeout, *io_context);
    }

    void connect(const std::shared_ptr<Session> &session) override {
      if(!session->connection->socket->lowest_layer().is_open()) {
        auto resolver = std::make_shared<asio::ip::tcp::resolver>(*io_context);
        session->connection->set_timeout(config.timeout_connect);
        resolver->async_resolve(query_host, query_service, [this, session, resolver](const error_code &ec, asio::ip::tcp::resolver::results_type results) {
          session->connection->cancel_timeout();
          auto lock = session->connection->handler_runner->continue_lock();
          if(!lock)
            return;
          if(!ec) {
            session->connection->set_timeout(config.timeout_connect);
            asio::async_connect(*session->connection->socket, results, [this, session, resolver](const error_code &ec, asio::ip::tcp::endpoint /*endpoint*/) {
              session->connection->cancel_timeout();
              auto lock = session->connection->handler_runner->continue_lock();
              if(!lock)
                return;
              if(!ec) {
                asio::ip::tcp::no_delay option(true);
                error_code ec;
                session->connection->socket->set_option(option, ec);
                this->write(session);
              }
              else
                session->callback(session->connection, ec);
            });
          }
          else
            session->callback(session->connection, ec);
        });
      }
      else
        write(session);
    }
  };
} // namespace gb::http

// Ported from Simple-Web-Server (https://github.com/eidheim/Simple-Web-Server)
// MIT License - Copyright (c) 2014-2018 Ole Christian Eidheim


#ifdef USE_STANDALONE_ASIO
#else
#endif

namespace gb::http {
  using HTTPS = asio::ssl::stream<asio::ip::tcp::socket>;

  template <>
  class Client<HTTPS> : public ClientBase<HTTPS> {
  public:
    Client(const std::string &server_port_path, bool verify_certificate = true, const std::string &cert_file = std::string(),
           const std::string &private_key_file = std::string(), const std::string &verify_file = std::string())
        : ClientBase<HTTPS>::ClientBase(server_port_path, 443), context(asio::ssl::context::tlsv12) {
      if(cert_file.size() > 0 && private_key_file.size() > 0) {
        context.use_certificate_chain_file(cert_file);
        context.use_private_key_file(private_key_file, asio::ssl::context::pem);
      }

      if(verify_certificate)
        context.set_verify_callback(asio::ssl::host_name_verification(host));

      if(verify_file.size() > 0)
        context.load_verify_file(verify_file);
      else
        context.set_default_verify_paths();

      if(verify_file.size() > 0 || verify_certificate)
        context.set_verify_mode(asio::ssl::verify_peer);
      else
        context.set_verify_mode(asio::ssl::verify_none);
    }

    /// 协程风格的异步 HTTPS 请求。
    /// 用法：auto resp = co_await client.CoRequest("GET", "/api/path");
    async_simple::coro::Lazy<std::shared_ptr<Response>>
    CoRequest(const std::string &method, const std::string &path = std::string("/"),
              string_view content = "",
              const CaseInsensitiveMultimap &header = CaseInsensitiveMultimap())
    {
      co_return co_await http::detail::HttpCallAwaiter<Response>{
        [this, method, path, content, header](const std::shared_ptr<http::detail::HttpAwaitState<Response>> &state) {
          this->request(method, path, content, header,
            [state](std::shared_ptr<Response> response, const std::error_code &ec) {
              state->Complete(std::move(response), ec);
            });
        }};
    }

  protected:
    asio::ssl::context context;

    std::shared_ptr<Connection> create_connection() noexcept override {
      return std::make_shared<Connection>(handler_runner, config.timeout, *io_context, context);
    }

    void connect(const std::shared_ptr<Session> &session) override {
      if(!session->connection->socket->lowest_layer().is_open()) {
        auto resolver = std::make_shared<asio::ip::tcp::resolver>(*io_context);
        resolver->async_resolve(query_host, query_service, [this, session, resolver](const error_code &ec, asio::ip::tcp::resolver::results_type results) {
          auto lock = session->connection->handler_runner->continue_lock();
          if(!lock)
            return;
          if(!ec) {
            session->connection->set_timeout(this->config.timeout_connect);
            asio::async_connect(session->connection->socket->lowest_layer(), results, [this, session, resolver](const error_code &ec, asio::ip::tcp::endpoint /*endpoint*/) {
              session->connection->cancel_timeout();
              auto lock = session->connection->handler_runner->continue_lock();
              if(!lock)
                return;
              if(!ec) {
                asio::ip::tcp::no_delay option(true);
                error_code ec;
                session->connection->socket->lowest_layer().set_option(option, ec);

                if(!this->config.proxy_server.empty()) {
                  auto write_buffer = std::make_shared<asio::streambuf>();
                  std::ostream write_stream(write_buffer.get());
                  auto host_port = this->host + ':' + std::to_string(this->port);
                  write_stream << "CONNECT " + host_port + " HTTP/1.1\r\n"
                               << "Host: " << host_port << "\r\n\r\n";
                  session->connection->set_timeout(this->config.timeout_connect);
                  asio::async_write(session->connection->socket->next_layer(), *write_buffer, [this, session, write_buffer](const error_code &ec, std::size_t /*bytes_transferred*/) {
                    session->connection->cancel_timeout();
                    auto lock = session->connection->handler_runner->continue_lock();
                    if(!lock)
                      return;
                    if(!ec) {
                      std::shared_ptr<Response> response(new Response(this->config.max_response_streambuf_size));
                      session->connection->set_timeout(this->config.timeout_connect);
                      asio::async_read_until(session->connection->socket->next_layer(), response->streambuf, "\r\n\r\n", [this, session, response](const error_code &ec, std::size_t /*bytes_transferred*/) {
                        session->connection->cancel_timeout();
                        auto lock = session->connection->handler_runner->continue_lock();
                        if(!lock)
                          return;
                        if((!ec || ec == asio::error::not_found) && response->streambuf.size() == response->streambuf.max_size()) {
                          session->callback(session->connection, make_error_code::make_error_code(errc::message_size));
                          return;
                        }
                        if(!ec) {
                          if(!ResponseMessage::parse(response->content, response->http_version, response->status_code, response->header))
                            session->callback(session->connection, make_error_code::make_error_code(errc::protocol_error));
                          else {
                            if(response->status_code.empty() || response->status_code.compare(0, 3, "200") != 0)
                              session->callback(session->connection, make_error_code::make_error_code(errc::permission_denied));
                            else
                              this->handshake(session);
                          }
                        }
                        else
                          session->callback(session->connection, ec);
                      });
                    }
                    else
                      session->callback(session->connection, ec);
                  });
                }
                else
                  this->handshake(session);
              }
              else
                session->callback(session->connection, ec);
            });
          }
          else
            session->callback(session->connection, ec);
        });
      }
      else
        write(session);
    }

    void handshake(const std::shared_ptr<Session> &session) {
      SSL_set_tlsext_host_name(session->connection->socket->native_handle(), this->host.c_str());

      session->connection->set_timeout(this->config.timeout_connect);
      session->connection->socket->async_handshake(asio::ssl::stream_base::client, [this, session](const error_code &ec) {
        session->connection->cancel_timeout();
        auto lock = session->connection->handler_runner->continue_lock();
        if(!lock)
          return;
        if(!ec)
          this->write(session);
        else
          session->callback(session->connection, ec);
      });
    }
  };
} // namespace gb::http

// HTTP Lua 路由桥 —— 把 Lua 注册的 HTTP handler 接入现有网络框架
//
// 线程模型（与 net.Listen 同构，对齐 Router 两种路由形式）：
//   - 注册（worker 线程，入口脚本 main.lua 广播执行）：sol::function 按 worker 分表存储，
//     归属各自 Lua state；路由配置（uid 提取方式）全局一份（幂等写）。
//   - 请求到达（IO 线程）：查路由配置 → 提取 uid → Router::GetExecutor(MT_Http, uid)
//     路由（uid==0 → main_worker / Policy::Stateful → 实体绑定 / Policy::Stateless → hash）。
//   - 执行（目标 worker 线程）：查【本 worker 自己的】func 表，owner 线程执行 Lua，
//     杜绝跨线程调用 sol::function。


namespace gb::http {

template <class socket_type>
class HttpLuaBridge
{
public:
    using ServerType = Server<socket_type>;
    using Response   = typename ServerType::Response;
    using Request    = typename ServerType::Request;

    static HttpLuaBridge& Instance()
    {
        static HttpLuaBridge instance;
        return instance;
    }

    // 挂载兜底 handler 到 server 的 default_resource（必须在 accept 之前调用）
    void BindServer(ServerType* server)
    {
        server_ = server;
        if (!server_)
            return;
        static const char* kMethods[] = {"GET", "POST", "PUT", "DELETE", "PATCH", "HEAD", "OPTIONS"};
        for (auto* m : kMethods)
            server_->default_resource[m] = MakeFallbackHandler();
    }

    // 测试收尾：在 Lua state 仍存活时释放本 bridge 持有的所有 sol::function，
    // 避免进程静态析构阶段单例析构到已关闭的 lua_State（堆损坏）。
    void Clear()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        route_cfg_.clear();
        worker_funcs_.clear();
    }

    // Lua 侧注册路由（worker 线程调用；广播注册，同 path 幂等）
    void Register(const std::string& method, const std::string& path,
                  sol::function func, const std::string& uid_source)
    {
        uint32_t worker_index = 0; // 默认 main_worker（主线程）
        auto     cur          = WorkerManager::Instance()->GetCurWorker();
        if (cur)
            worker_index = cur->GetIndex();

        std::lock_guard<std::mutex> lock(mutex_);
        route_cfg_[path][method]                 = RouteCfg{uid_source};
        worker_funcs_[worker_index][path][method] = std::move(func);
    }

private:
    HttpLuaBridge()                            = default;
    HttpLuaBridge(const HttpLuaBridge&)        = delete;
    HttpLuaBridge& operator=(const HttpLuaBridge&) = delete;

    struct RouteCfg
    {
        std::string uid_source; // "query:xxx" / "header:xxx" / ""（默认 uid=0 → main_worker）
    };

    using RouteTable  = std::unordered_map<std::string, std::unordered_map<std::string, RouteCfg>>;
    using FuncTable   = std::unordered_map<std::string, std::unordered_map<std::string, sol::function>>;
    using WorkerTable = std::unordered_map<uint32_t, FuncTable>;

    static uint64_t ExtractUid(const std::string& source, const std::shared_ptr<Request>& req)
    {
        if (source.empty() || !req)
            return 0;
        auto sep = source.find(':');
        if (sep == std::string::npos)
            return 0;
        auto kind = source.substr(0, sep);
        auto name = source.substr(sep + 1);
        if (kind == "query")
        {
            std::string_view qs(req->query_string);
            std::size_t      pos = 0;
            while (pos < qs.size())
            {
                auto amp  = qs.find('&', pos);
                auto part = qs.substr(pos, (amp == std::string_view::npos) ? std::string_view::npos : amp - pos);
                auto eq   = part.find('=');
                if (eq != std::string_view::npos && part.substr(0, eq) == name)
                    return std::strtoull(std::string(part.substr(eq + 1)).c_str(), nullptr, 10);
                if (amp == std::string_view::npos)
                    break;
                pos = amp + 1;
            }
            return 0;
        }
        if (kind == "header")
        {
            auto range = req->header.equal_range(name);
            if (range.first == range.second)
                return 0;
            return std::strtoull(range.first->second.c_str(), nullptr, 10);
        }
        return 0;
    }

    void Send404(const std::shared_ptr<Response>& res) const
    {
        if (!res)
            return;
        res->write(StatusCode::client_error_not_found, "Not Found");
        res->send();
    }

    std::function<void(std::shared_ptr<Response>, std::shared_ptr<Request>)> MakeFallbackHandler()
    {
        return [this](std::shared_ptr<Response> res, std::shared_ptr<Request> req) {
            const auto& method = req->method;
            const auto& path   = req->path;

            // 查路由配置（IO 线程读）
            RouteCfg cfg{};
            {
                std::lock_guard<std::mutex> lock(mutex_);
                auto pit = route_cfg_.find(path);
                if (pit == route_cfg_.end())
                {
                    Send404(res);
                    return;
                }
                auto mit = pit->second.find(method);
                if (mit == pit->second.end())
                {
                    Send404(res);
                    return;
                }
                cfg = mit->second;
            }

            // 提取路由键，按 Router 语义路由（uid==0→main / Stateful→实体 / Stateless→hash）
            uint64_t uid = ExtractUid(cfg.uid_source, req);
            auto executor = NetworkManager::Instance()->GetRouter().GetExecutor(MT_Http, uid);
            if (!executor.HasWorker())
            {
                Send404(res); // Stateful 未绑定实体 / worker 集为空
                return;
            }

            // 异步模式：handler 返回时不自动发送，由 Lua 侧（或 Response 析构兜底）发送
            res->set_async();

            // trace 上下文跨 Worker 线程传播（Request 已在 IO 线程解析 X-Trace-Id）
            const std::string trace_id = req->trace_id();

            executor.Dispatch([this, res, req, path, method, trace_id]() {
                gb::trace::ScopedTrace trace_scope(trace_id);
                sol::function func;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    uint32_t idx = 0;
                    auto     cur = WorkerManager::Instance()->GetCurWorker();
                    if (cur)
                        idx = cur->GetIndex();
                    auto wit = worker_funcs_.find(idx);
                    if (wit == worker_funcs_.end())
                    {
                        Send404(res);
                        return;
                    }
                    auto pit = wit->second.find(path);
                    if (pit == wit->second.end())
                    {
                        Send404(res);
                        return;
                    }
                    auto mit = pit->second.find(method);
                    if (mit == pit->second.end())
                    {
                        Send404(res);
                        return;
                    }
                    func = mit->second;
                }
                // owner 线程执行本 worker 自己的 Lua state
                try
                {
                    func(res, req);
                }
                catch (const std::exception& e)
                {
                    gb::log::Error(std::source_location::current(), "http lua handler error: {}", e.what());
                    Send404(res);
                }
                catch (...)
                {
                    gb::log::Error(std::source_location::current(), "http lua handler unknown error");
                    Send404(res);
                }
            });
        };
    }

    ServerType*          server_{nullptr};
    mutable std::mutex   mutex_;
    RouteTable           route_cfg_;    // path → method → {uid_source}：路由配置表
    WorkerTable          worker_funcs_; // worker_index → path → method → sol::function：Worker 处理器表
};

// HTTP / HTTPS 两套 bridge 的测试收尾清理（实现在 register_http.cpp）。
void ClearHttpLuaBridges();

} // namespace gb::http

void register_http(std::shared_ptr<Script>& scriptPtr);

} // export
