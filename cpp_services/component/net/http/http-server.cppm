// ============================================================================
// gb.net.http : server — ServerBase/Session/Request/Response/Connection 与 Server<HTTP>
// ============================================================================
module;
#include <chrono>
#include <cstddef>
#include <exception>
#include <ostream>
#include <utility>
#include <map>
#include <string>
#include <vector>
#include <atomic>
#include <iostream>
#include <memory>
#ifdef __SSE2__
#include <emmintrin.h>
#elif defined(_MSC_VER) && _MSC_VER >= 1800 && (defined(_M_X64) || defined(_M_IX86))
#include <intrin.h>
#else
#endif
#include <istream>
#include <functional>
#include <limits>
#include <string_view>
#include <cctype>
#include <mutex>
#include <thread>
#include <unordered_set>
#include <asio.hpp>
#include <asio/steady_timer.hpp>
#include <regex>
#include <asio/ssl.hpp>
#include <algorithm>

export module gb.net.http : server;
import gb.base.buffer;
import gb.base.trace;
import gb.net.base;
import :status;
import :utility;
import :lock;
import :crypto;
import :api;
export {
namespace gb::http {
  using error_code = std::error_code;
  using errc = std::errc;
  namespace make_error_code = std;
} // namespace gb::http

// 2017 年末 TODO：移除以下检查，始终使用 std::regex
namespace gb::http {
  namespace regex = std;
}

namespace gb::http {
  template <class socket_type>
  class Server;

  template <class socket_type>
  class ServerBase {
  protected:
    class Session;

  public:
    class Response : public std::enable_shared_from_this<Response>, public std::ostream {
      friend class ServerBase<socket_type>;
      friend class Server<socket_type>;

      asio::streambuf streambuf;

      std::shared_ptr<Session> session;
      long timeout_content;

      /// 响应是否已发送（手动 send 或自动 send 均置位）。
      /// 防止 handler 手动 send() 后，Response 析构时被框架重复发送。
      std::atomic<bool> sent_{false};
      /// 异步 handler 模式标记（set_async 置位）。
      /// 语义：handler 返回时不自动发送，由调用方持有 Response 稍后手动 send()。
      std::atomic<bool> async_mode_{false};
      /// 本次请求的 trace_id（由 ServerBase 设置，write_header 自动回写到响应头）。
      std::string trace_id_;

      Response(std::shared_ptr<Session> session, long timeout_content) noexcept : std::ostream(&streambuf), session(std::move(session)), timeout_content(timeout_content) {}

      template <typename size_type>
      void write_header(const CaseInsensitiveMultimap &header, size_type size) {
        bool content_length_written = false;
        bool chunked_transfer_encoding = false;
        bool trace_header_written = false;
        for(auto &field : header) {
          if(!content_length_written && case_insensitive_equal(field.first, "content-length"))
            content_length_written = true;
          else if(!chunked_transfer_encoding && case_insensitive_equal(field.first, "transfer-encoding") && case_insensitive_equal(field.second, "chunked"))
            chunked_transfer_encoding = true;
          else if(!trace_header_written && case_insensitive_equal(field.first, gb::trace::kHeaderName))
            trace_header_written = true;

          *this << field.first << ": " << field.second << "\r\n";
        }
        // 自动回写 trace_id（handler 已显式指定时不重复添加）
        if(!trace_header_written && !trace_id_.empty())
          *this << gb::trace::kHeaderName << ": " << trace_id_ << "\r\n";
        if(!content_length_written && !chunked_transfer_encoding && !close_connection_after_response)
          *this << "Content-Length: " << size << "\r\n\r\n";
        else
          *this << "\r\n";
      }

    public:
      std::size_t size() noexcept {
        return streambuf.size();
      }

      /// 标记为异步 handler：handler 返回时不自动发送响应，
      /// 由调用方持有 shared_ptr<Response>，在异步逻辑完成后手动 send()。
      /// 注意：忘调 send() 时 Response 析构仍会兜底发送当前内容（不挂死连接）。
      void set_async() noexcept {
        async_mode_.store(true, std::memory_order_release);
      }

      /// 如果需要递归发送长消息的各个部分，请使用此函数
      void send(const std::function<void(const error_code &)> &callback = nullptr) noexcept {
        sent_.store(true, std::memory_order_release);
        session->connection->set_timeout(timeout_content);
        auto self = this->shared_from_this(); // 保持 Response 实例在后续 async_write 期间存活
        asio::async_write(*session->connection->socket, streambuf, [self, callback](const error_code &ec, std::size_t /*bytes_transferred*/) {
          self->session->connection->cancel_timeout();
          auto lock = self->session->connection->handler_runner->continue_lock();
          if(!lock)
            return;
          if(callback)
            callback(ec);
        });
      }

      /// 使用 std::ostream::write 直接写入流缓冲区
      void write(const char_type *ptr, std::streamsize n) {
        std::ostream::write(ptr, n);
      }

      /// 便捷函数：写入状态行、可选的响应头字段及空内容
      void write(StatusCode status_code = StatusCode::success_ok, const CaseInsensitiveMultimap &header = CaseInsensitiveMultimap()) {
        *this << "HTTP/1.1 " << gb::http::status_code(status_code) << "\r\n";
        write_header(header, 0);
      }

      /// 便捷函数：写入状态行、响应头字段及内容
      void write(StatusCode status_code, const std::string &content, const CaseInsensitiveMultimap &header = CaseInsensitiveMultimap()) {
        *this << "HTTP/1.1 " << gb::http::status_code(status_code) << "\r\n";
        write_header(header, content.size());
        if(!content.empty())
          *this << content;
      }

      /// 便捷函数：写入状态行、响应头字段及内容
      void write(StatusCode status_code, std::istream &content, const CaseInsensitiveMultimap &header = CaseInsensitiveMultimap()) {
        *this << "HTTP/1.1 " << gb::http::status_code(status_code) << "\r\n";
        content.seekg(0, std::ios::end);
        auto size = content.tellg();
        content.seekg(0, std::ios::beg);
        write_header(header, size);
        if(size)
          *this << content.rdbuf();
      }

      /// 便捷函数：写入成功状态行、响应头字段及内容
      void write(const std::string &content, const CaseInsensitiveMultimap &header = CaseInsensitiveMultimap()) {
        write(StatusCode::success_ok, content, header);
      }

      /// 便捷函数：写入成功状态行、响应头字段及内容
      void write(std::istream &content, const CaseInsensitiveMultimap &header = CaseInsensitiveMultimap()) {
        write(StatusCode::success_ok, content, header);
      }

      /// 便捷函数：写入成功状态行及响应头字段
      void write(const CaseInsensitiveMultimap &header) {
        write(StatusCode::success_ok, std::string(), header);
      }

      /// 若为 true，则在响应发送完毕后强制服务器关闭连接。
      ///
      /// 实现未指定内容长度的 HTTP/1.0 服务器时很有用。
      bool close_connection_after_response = false;
    };

    class Content : public std::istream {
      friend class ServerBase<socket_type>;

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

    class Request {
      friend class ServerBase<socket_type>;
      friend class Server<socket_type>;
      friend class Session;

      asio::streambuf streambuf;

      Request(std::size_t max_request_streambuf_size, std::shared_ptr<asio::ip::tcp::endpoint> remote_endpoint) noexcept
          : streambuf(max_request_streambuf_size), content(streambuf), remote_endpoint(std::move(remote_endpoint)) {}

    public:
      std::string method, path, query_string, http_version;

      Content content;

      CaseInsensitiveMultimap header;

      regex::smatch path_match;

      std::shared_ptr<asio::ip::tcp::endpoint> remote_endpoint;

      /// 请求头被完整读取的时间点。
      std::chrono::system_clock::time_point header_read_time;

      std::string remote_endpoint_address() noexcept {
        try {
          return remote_endpoint->address().to_string();
        }
        catch(...) {
          return std::string();
        }
      }

      unsigned short remote_endpoint_port() noexcept {
        return remote_endpoint->port();
      }

      /// 返回查询键及其百分号解码后的值。
      CaseInsensitiveMultimap parse_query_string() noexcept {
        return gb::http::QueryString::parse(query_string);
      }

      /// 当前请求的 trace_id（由 ServerBase 从 X-Trace-Id 头归一化或自动生成）。
      const std::string& trace_id() const noexcept {
        return trace_id_;
      }

    private:
      std::string trace_id_;
    };

  protected:
    class Connection : public std::enable_shared_from_this<Connection> {
    public:
      template <typename... Args>
      Connection(std::shared_ptr<ScopeRunner> handler_runner, Args &&... args) noexcept : handler_runner(std::move(handler_runner)), socket(new socket_type(std::forward<Args>(args)...)) {}

      std::shared_ptr<ScopeRunner> handler_runner;

      std::unique_ptr<socket_type> socket; // Socket 必须用 unique_ptr，因为 asio::ssl::stream<asio::ip::tcp::socket> 不可移动
      std::mutex socket_close_mutex;

      std::unique_ptr<asio::steady_timer> timer;

      std::shared_ptr<asio::ip::tcp::endpoint> remote_endpoint;

      void close() noexcept {
        error_code ec;
        std::unique_lock<std::mutex> lock(socket_close_mutex); // 以下操作需要按顺序执行
        socket->lowest_layer().shutdown(asio::ip::tcp::socket::shutdown_both, ec);
        socket->lowest_layer().close(ec);
      }

      void set_timeout(long seconds) noexcept {
        if(seconds == 0) {
          timer = nullptr;
          return;
        }

        auto &io_context = static_cast<asio::io_context &>(asio::query(socket->get_executor(), asio::execution::context));
        timer = std::unique_ptr<asio::steady_timer>(new asio::steady_timer(io_context));
        timer->expires_after(std::chrono::seconds(seconds));
        auto self = this->shared_from_this();
        timer->async_wait([self](const error_code &ec) {
          if(!ec)
            self->close();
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
      Session(std::size_t max_request_streambuf_size, std::shared_ptr<Connection> connection) noexcept : connection(std::move(connection)) {
        if(!this->connection->remote_endpoint) {
          error_code ec;
          this->connection->remote_endpoint = std::make_shared<asio::ip::tcp::endpoint>(this->connection->socket->lowest_layer().remote_endpoint(ec));
        }
        request = std::shared_ptr<Request>(new Request(max_request_streambuf_size, this->connection->remote_endpoint));
      }

      std::shared_ptr<Connection> connection;
      std::shared_ptr<Request> request;
    };

  public:
    class Config {
      friend class ServerBase<socket_type>;

      Config(unsigned short port) noexcept : port(port) {}

    public:
      /// 使用的端口号。HTTP 默认为 80，HTTPS 默认为 443。设为 0 表示获取自动分配的端口。
      unsigned short port;
    /// 若未设置 io_context，则指定调用 start() 时服务器使用的线程数。
    /// 默认为 1 个线程。
    std::size_t thread_pool_size = 1;
      /// 请求处理超时时间。默认 5 秒。
      long timeout_request = 5;
      /// 内容处理超时时间。默认 300 秒。
      long timeout_content = 300;
      /// 请求流缓冲区的最大大小。默认为架构最大值。
      /// 达到该限制将返回 message_size 错误码。
      std::size_t max_request_streambuf_size = std::numeric_limits<std::size_t>::max();
      /// IPv4 点分十进制地址或 IPv6 十六进制表示法地址。
      /// 若为空，则监听所有地址。
      std::string address;
      /// 设为 false 可避免绑定到已被占用的地址。默认为 true。
      bool reuse_address = true;
    };
    /// 在调用 start() 前设置。
    Config config;

  private:
    class regex_orderable : public regex::regex {
      std::string str;

    public:
      regex_orderable(const char *regex_cstr) : regex::regex(regex_cstr), str(regex_cstr) {}
      regex_orderable(std::string regex_str) : regex::regex(regex_str), str(std::move(regex_str)) {}
      bool operator<(const regex_orderable &rhs) const noexcept {
        return str < rhs.str;
      }
    };

  public:
    /// 警告：调用 start() 后不要添加或移除资源
    std::map<regex_orderable, std::map<std::string, std::function<void(std::shared_ptr<typename ServerBase<socket_type>::Response>, std::shared_ptr<typename ServerBase<socket_type>::Request>)>>> resource;

    std::map<std::string, std::function<void(std::shared_ptr<typename ServerBase<socket_type>::Response>, std::shared_ptr<typename ServerBase<socket_type>::Request>)>> default_resource;

    std::function<void(std::shared_ptr<typename ServerBase<socket_type>::Request>, const error_code &)> on_error;

    std::function<void(std::unique_ptr<socket_type> &, std::shared_ptr<typename ServerBase<socket_type>::Request>)> on_upgrade;

    /// 如果你有自己的 asio::io_context，在运行 start() 前把指针存到这里。
    std::shared_ptr<asio::io_context> io_context;

    /// 可选：外部提供的 io_context（非拥有，通常来自 IoServicePool 的 IoWorker）。
    /// 设置后 bind() 不再自建 io_context；accept_and_run() 只做 listen + accept 即返回，
    /// 不阻塞、不启动任何线程（io_context 由外部线程运行，生命周期与停止由外部负责）。
    asio::io_context *external_io_context = nullptr;

    /// 连接 io_context 选择器：把每个新连接分布到池中的不同 io_context
    /// （与 TCP Listener 的 IoServicePool::GetIoService() 轮询一致）。
    /// 为空时连接使用 acceptor 的 io_context。返回的 io_context 必须正被某个线程运行。
    std::function<asio::io_context &()> io_context_selector;

    /// 如果预先知道服务器端口，请改用 start()。
    /// 返回分配的端口。若未设置 io_context，则改为创建内部 io_context。
    /// 在 accept_and_run() 之前调用。
    unsigned short bind() {
      asio::ip::tcp::endpoint endpoint;
      if(config.address.size() > 0)
        endpoint = asio::ip::tcp::endpoint(asio::ip::make_address(config.address), config.port);
      else
        endpoint = asio::ip::tcp::endpoint(asio::ip::tcp::v4(), config.port);

      if(!io_context) {
        if(external_io_context) {
          // 外部 io_context（不拥有）：空删除器别名，accept_and_run()/stop() 不会运行/停止它
          io_context = std::shared_ptr<asio::io_context>(external_io_context, [](asio::io_context *) {});
        }
        else {
          io_context = std::make_shared<asio::io_context>();
          internal_io_context = true;
        }
      }

      if(!acceptor)
        acceptor = std::unique_ptr<asio::ip::tcp::acceptor>(new asio::ip::tcp::acceptor(*io_context));
      acceptor->open(endpoint.protocol());
      acceptor->set_option(asio::socket_base::reuse_address(config.reuse_address));
      acceptor->bind(endpoint);

      after_bind();

      return acceptor->local_endpoint().port();
    }

    /// 如果预先知道服务器端口，请改用 start()。
    /// 接受请求；若调用 bind() 前未设置 io_context，则运行内部 io_context。
    /// 在 bind() 之后调用。
    void accept_and_run() {
      acceptor->listen();
      accept();

      if(internal_io_context) {
        if(io_context->stopped())
          io_context->restart();

        // 若 thread_pool_size>1，在 (thread_pool_size-1) 个线程中运行 io_context.run() 实现线程池
        threads.clear();
        for(std::size_t c = 1; c < config.thread_pool_size; c++) {
          threads.emplace_back([this]() {
            this->io_context->run();
          });
        }

        // 主线程
        if(config.thread_pool_size > 0)
          io_context->run();

        // 等待其余线程（如果有）结束
        for(auto &t : threads)
          t.join();
      }
    }

    /// 通过调用 bind() 和 accept_and_run() 启动服务器
    void start() {
      bind();
      accept_and_run();
    }

    /// 停止接受新请求，并关闭当前连接。
    void stop() noexcept {
      if(acceptor) {
        error_code ec;
        acceptor->close(ec);

        {
          std::unique_lock<std::mutex> lock(*connections_mutex);
          for(auto &connection : *connections)
            connection->close();
          connections->clear();
        }

        if(internal_io_context)
          io_context->stop();
      }
    }

    virtual ~ServerBase() noexcept {
      handler_runner->stop();
      stop();
    }

  protected:
    bool internal_io_context = false;

    std::unique_ptr<asio::ip::tcp::acceptor> acceptor;
    std::vector<std::thread> threads;

    std::shared_ptr<std::unordered_set<Connection *>> connections;
    std::shared_ptr<std::mutex> connections_mutex;

    std::shared_ptr<ScopeRunner> handler_runner;

    ServerBase(unsigned short port) noexcept : config(port), connections(new std::unordered_set<Connection *>()), connections_mutex(new std::mutex()), handler_runner(new ScopeRunner()) {}

    virtual void after_bind() {}
    virtual void accept() = 0;

    /// 连接应使用的 io_context：有选择器则用选择器，否则用 acceptor 的 io_context。
    asio::io_context &connection_io_context() noexcept {
      if(io_context_selector)
        return io_context_selector();
      return *io_context;
    }

    template <typename... Args>
    std::shared_ptr<Connection> create_connection(Args &&... args) noexcept {
      auto connections = this->connections;
      auto connections_mutex = this->connections_mutex;
      auto connection = std::shared_ptr<Connection>(new Connection(handler_runner, std::forward<Args>(args)...), [connections, connections_mutex](Connection *connection) {
        {
          std::unique_lock<std::mutex> lock(*connections_mutex);
          auto it = connections->find(connection);
          if(it != connections->end())
            connections->erase(it);
        }
        delete connection;
      });
      {
        std::unique_lock<std::mutex> lock(*connections_mutex);
        connections->emplace(connection.get());
      }
      return connection;
    }

    /// 严格解析单个 Content-Length 值：纯十进制数字（允许两侧 OWS），拒绝符号、十六进制、
    /// 尾随字符与溢出。
    static bool ParseContentLengthValue(std::string_view value, std::uint64_t &out) noexcept {
      while(!value.empty() && (value.front() == ' ' || value.front() == '\t'))
        value.remove_prefix(1);
      while(!value.empty() && (value.back() == ' ' || value.back() == '\t'))
        value.remove_suffix(1);
      if(value.empty() || value.size() > 20)
        return false;
      std::uint64_t result = 0;
      for(const char c : value) {
        if(c < '0' || c > '9')
          return false;
        const std::uint64_t digit = static_cast<std::uint64_t>(c - '0');
        if(result > (std::numeric_limits<std::uint64_t>::max() - digit) / 10)
          return false;
        result = result * 10 + digit;
      }
      out = result;
      return true;
    }

    /// Content-Length 只允许出现一个值（多个同名头也允许，但值必须相同）；
    /// 值非法或互相冲突一律拒绝，避免 CL.CL 走私。
    static bool ParseContentLength(const CaseInsensitiveMultimap &header, std::uint64_t &length) noexcept {
      bool found = false;
      std::uint64_t value = 0;
      const auto range = header.equal_range("Content-Length");
      for(auto it = range.first; it != range.second; ++it) {
        // 单个头字段值里以逗号分隔的多个 CL 也按重复处理，必须全部合法且一致。
        std::string_view remaining = it->second;
        while(!remaining.empty()) {
          const auto comma = remaining.find(',');
          std::uint64_t parsed = 0;
          if(!ParseContentLengthValue(remaining.substr(0, comma), parsed))
            return false;
          if(found && parsed != value)
            return false;
          found = true;
          value = parsed;
          remaining = comma == std::string_view::npos ? std::string_view{} : remaining.substr(comma + 1);
        }
      }
      length = value;
      return true;
    }

    /// Transfer-Encoding 只接受唯一的 "chunked"（大小写无关）。
    static bool HasOnlyChunkedEncoding(const CaseInsensitiveMultimap &header, bool &present) noexcept {
      present = false;
      const auto range = header.equal_range("Transfer-Encoding");
      for(auto it = range.first; it != range.second; ++it) {
        if(present)
          return false; // 多个 Transfer-Encoding 头：拒绝
        present = true;
        std::string_view value = it->second;
        while(!value.empty() && (value.front() == ' ' || value.front() == '\t'))
          value.remove_prefix(1);
        while(!value.empty() && (value.back() == ' ' || value.back() == '\t'))
          value.remove_suffix(1);
        static constexpr std::string_view kChunked = "chunked";
        if(value.size() != kChunked.size())
          return false;
        for(std::size_t i = 0; i < value.size(); ++i) {
          if(static_cast<char>(std::tolower(static_cast<unsigned char>(value[i]))) != kChunked[i])
            return false;
        }
      }
      return true;
    }

    /// 严格解析 chunk-size 行（不含 CRLF）：十六进制数字，可带 ";扩展"，拒绝符号/空白/控制字符。
    static bool ParseChunkSizeLine(std::string_view line, std::uint64_t &size) noexcept {
      const auto semi = line.find(';');
      std::string_view digits = semi == std::string_view::npos ? line : line.substr(0, semi);
      while(!digits.empty() && (digits.front() == ' ' || digits.front() == '\t'))
        digits.remove_prefix(1);
      while(!digits.empty() && (digits.back() == ' ' || digits.back() == '\t'))
        digits.remove_suffix(1);
      if(digits.empty() || digits.size() > 16)
        return false;
      std::uint64_t value = 0;
      for(const char c : digits) {
        unsigned nibble = 0;
        if(c >= '0' && c <= '9')
          nibble = static_cast<unsigned>(c - '0');
        else if(c >= 'a' && c <= 'f')
          nibble = static_cast<unsigned>(c - 'a' + 10);
        else if(c >= 'A' && c <= 'F')
          nibble = static_cast<unsigned>(c - 'A' + 10);
        else
          return false;
        if(value > (std::numeric_limits<std::uint64_t>::max() >> 4))
          return false;
        value = (value << 4) | nibble;
      }
      if(semi != std::string_view::npos) {
        // 扩展内容不解释，但拒绝控制字符（保留合法可打印扩展）。
        const auto ext = line.substr(semi + 1);
        for(const char c : ext) {
          const auto u = static_cast<unsigned char>(c);
          if((u < 0x20 && c != '\t') || u == 0x7f)
            return false;
        }
      }
      size = value;
      return true;
    }

    /// 协议错误 / 超限：返回明确状态码，并在响应写完后关闭连接（协议错误或超大报文不复用连接）。
    void reject(const std::shared_ptr<Session> &session, StatusCode code, errc reason) {
      if(!session || !session->connection)
        return;
      auto connection = session->connection;
      auto response = std::shared_ptr<Response>(new Response(session, this->config.timeout_content));
      response->close_connection_after_response = true;
      response->write(code);
      response->send([connection](const error_code &) { connection->close(); });
      if(this->on_error) {
        try {
          this->on_error(session->request, make_error_code::make_error_code(reason));
        }
        catch(...) {}
      }
    }

    /// 当前 streambuf 中已缓冲的数据视图（不消费）。
    static std::string_view buffered_view(const asio::streambuf &buf) noexcept {
      const auto data = buf.data();
      return std::string_view(static_cast<const char *>(data.data()), data.size());
    }

    /// 读取一行（含 CRLF，长度上限受 max_request_streambuf_size 约束）；成功时回调拿到的 line 不含 CRLF。
    /// 与 async_read_until 不同，这里不依赖 bytes_transferred，而是直接在缓冲区里查找分隔符，
    /// 因此对“请求头读超时后已缓冲的下一行/流水线字节”也成立。
    template <typename Handler>
    void read_crlf_line(const std::shared_ptr<Session> &session, std::size_t total_used, Handler &&handler) {
      auto consume_available = [&]() -> bool {
        const auto view = buffered_view(session->request->streambuf);
        const auto pos = view.find("\r\n");
        if(pos == std::string_view::npos)
          return false;
        std::string line(view.substr(0, pos));
        session->request->streambuf.consume(pos + 2);
        handler(line);
        return true;
      };
      if(consume_available())
        return;
      if(total_used >= this->config.max_request_streambuf_size || session->request->streambuf.size() >= session->request->streambuf.max_size()) {
        reject(session, StatusCode::client_error_payload_too_large, errc::message_size);
        return;
      }
      session->connection->set_timeout(config.timeout_content);
      asio::async_read_until(*session->connection->socket, session->request->streambuf, "\r\n", [this, session, total_used, handler = std::forward<Handler>(handler)](const error_code &ec, std::size_t) mutable {
        session->connection->cancel_timeout();
        auto lock = session->connection->handler_runner->continue_lock();
        if(!lock)
          return;
        if(ec) {
          if(ec == asio::error::not_found)
            reject(session, StatusCode::client_error_payload_too_large, errc::message_size);
          else if(ec != asio::error::operation_aborted)
            reject(session, StatusCode::client_error_bad_request, errc::protocol_error);
          return;
        }
        const auto view = buffered_view(session->request->streambuf);
        const auto pos = view.find("\r\n");
        if(pos == std::string_view::npos) {
          reject(session, StatusCode::client_error_bad_request, errc::protocol_error);
          return;
        }
        std::string line(view.substr(0, pos));
        session->request->streambuf.consume(pos + 2);
        handler(line);
      });
    }

    /// 确保 streambuf 中至少缓冲区有 need 字节（不消费）；不够就继续读。
    template <typename Handler>
    void ensure_buffered(const std::shared_ptr<Session> &session, std::size_t need, Handler &&handler) {
      if(session->request->streambuf.size() >= need) {
        handler();
        return;
      }
      if(need > this->config.max_request_streambuf_size) {
        reject(session, StatusCode::client_error_payload_too_large, errc::message_size);
        return;
      }
      session->connection->set_timeout(config.timeout_content);
      asio::async_read(*session->connection->socket, session->request->streambuf, asio::transfer_exactly(need - session->request->streambuf.size()), [this, session, need, handler = std::forward<Handler>(handler)](const error_code &ec, std::size_t) mutable {
        session->connection->cancel_timeout();
        auto lock = session->connection->handler_runner->continue_lock();
        if(!lock)
          return;
        if(ec) {
          if(ec != asio::error::operation_aborted)
            reject(session, StatusCode::client_error_bad_request, errc::protocol_error);
          return;
        }
        if(session->request->streambuf.size() < need) {
          reject(session, StatusCode::client_error_bad_request, errc::protocol_error);
          return;
        }
        handler();
      });
    }

    void read(const std::shared_ptr<Session> &session) {
      session->connection->set_timeout(config.timeout_request);
      asio::async_read_until(*session->connection->socket, session->request->streambuf, "\r\n\r\n", [this, session](const error_code &ec, std::size_t /*bytes_transferred*/) {
        session->connection->cancel_timeout();
        auto lock = session->connection->handler_runner->continue_lock();
        if(!lock)
          return;
        session->request->header_read_time = std::chrono::system_clock::now();
        if(ec) {
          if(ec == asio::error::not_found)
            reject(session, StatusCode::client_error_payload_too_large, errc::message_size);
          else if(ec != asio::error::operation_aborted)
            reject(session, StatusCode::client_error_bad_request, errc::protocol_error);
          else if(this->on_error)
            this->on_error(session->request, ec);
          return;
        }
        if(!RequestMessage::parse(session->request->content, session->request->method, session->request->path,
                                  session->request->query_string, session->request->http_version, session->request->header)) {
          reject(session, StatusCode::client_error_bad_request, errc::protocol_error);
          return;
        }
        // 头解析已消费完请求头（含空行），streambuf 里剩下的是本次已缓冲的 body 或流水线字节。
        const std::size_t already = session->request->streambuf.size();
        const bool has_length = session->request->header.find("Content-Length") != session->request->header.end();
        bool has_encoding = false;
        if(!HasOnlyChunkedEncoding(session->request->header, has_encoding)) {
          reject(session, StatusCode::client_error_bad_request, errc::protocol_error);
          return;
        }
        // CL 与 TE 并存是明确的走私歧义，直接拒绝。
        if(has_length && has_encoding) {
          reject(session, StatusCode::client_error_bad_request, errc::protocol_error);
          return;
        }
        if(has_length) {
          std::uint64_t content_length = 0;
          if(!ParseContentLength(session->request->header, content_length)) {
            reject(session, StatusCode::client_error_bad_request, errc::protocol_error);
            return;
          }
          if(content_length > this->config.max_request_streambuf_size) {
            reject(session, StatusCode::client_error_payload_too_large, errc::message_size);
            return;
          }
          if(already > content_length) {
            // 已缓冲字节多于声明的 body：多余字节来源不明（流水线或走私），拒绝并关闭。
            reject(session, StatusCode::client_error_bad_request, errc::protocol_error);
            return;
          }
          if(already < content_length) {
            const std::size_t need = static_cast<std::size_t>(content_length);
            ensure_buffered(session, need, [this, session, content_length]() {
              if(session->request->streambuf.size() != content_length) {
                reject(session, StatusCode::client_error_bad_request, errc::protocol_error);
                return;
              }
              this->find_resource(session);
            });
            return;
          }
          this->find_resource(session);
          return;
        }
        if(has_encoding) {
          auto body = std::make_shared<std::string>();
          auto used = std::make_shared<std::size_t>(0);
          read_chunk_size_line(session, body, used);
          return;
        }
        // 没有 CL/TE 的请求不带 body；已有多余字节按协议错误处理。
        if(already != 0) {
          reject(session, StatusCode::client_error_bad_request, errc::protocol_error);
          return;
        }
        this->find_resource(session);
      });
    }

    /// chunked 传输：严格按 RFC 9112 读取；payload 总量与分块行/扩展均受请求上限约束。
    void read_chunk_size_line(const std::shared_ptr<Session> &session, const std::shared_ptr<std::string> &body, const std::shared_ptr<std::size_t> &used) {
      read_crlf_line(session, *used, [this, session, body, used](std::string line) {
        std::uint64_t chunk_size = 0;
        if(!ParseChunkSizeLine(line, chunk_size)) {
          reject(session, StatusCode::client_error_bad_request, errc::protocol_error);
          return;
        }
        *used += line.size() + 2;
        if(*used > this->config.max_request_streambuf_size || chunk_size > static_cast<std::uint64_t>(this->config.max_request_streambuf_size) ||
           chunk_size > static_cast<std::uint64_t>(this->config.max_request_streambuf_size - *used)) {
          reject(session, StatusCode::client_error_payload_too_large, errc::message_size);
          return;
        }
        if(chunk_size == 0) {
          read_chunk_trailer_lines(session, body, used);
          return;
        }
        const std::size_t payload = static_cast<std::size_t>(chunk_size);
        const std::size_t need = payload + 2; // 数据 + CRLF
        if(*used + need > this->config.max_request_streambuf_size) {
          reject(session, StatusCode::client_error_payload_too_large, errc::message_size);
          return;
        }
        ensure_buffered(session, need, [this, session, body, used, payload, need]() {
          const auto view = buffered_view(session->request->streambuf);
          if(view.size() < need || view.substr(payload, 2) != "\r\n") {
            reject(session, StatusCode::client_error_bad_request, errc::protocol_error);
            return;
          }
          body->append(view.data(), payload);
          session->request->streambuf.consume(need);
          *used += need;
          read_chunk_size_line(session, body, used);
        });
      });
    }

    void read_chunk_trailer_lines(const std::shared_ptr<Session> &session, const std::shared_ptr<std::string> &body, const std::shared_ptr<std::size_t> &used) {
      read_crlf_line(session, *used, [this, session, body, used](std::string line) {
        *used += line.size() + 2;
        if(*used > this->config.max_request_streambuf_size) {
          reject(session, StatusCode::client_error_payload_too_large, errc::message_size);
          return;
        }
        if(!line.empty()) {
          // Trailer 字段：仅接受 "token: value" 形式，值不参与业务；继续读取直到空行。
          const auto colon = line.find(':');
          if(colon == std::string::npos || colon == 0) {
            reject(session, StatusCode::client_error_bad_request, errc::protocol_error);
            return;
          }
          read_chunk_trailer_lines(session, body, used);
          return;
        }
        // 结束空行：把解码后的 body 交还给 request streambuf，供 handler 以标准流读取。
        if(body->size() > this->config.max_request_streambuf_size) {
          reject(session, StatusCode::client_error_payload_too_large, errc::message_size);
          return;
        }
        if(!body->empty()) {
          std::ostream body_stream(&session->request->streambuf);
          body_stream.write(body->data(), static_cast<std::streamsize>(body->size()));
        }
        this->find_resource(session);
      });
    }

    void find_resource(const std::shared_ptr<Session> &session) {
      // 升级连接
      if(on_upgrade) {
        auto it = session->request->header.find("Upgrade");
        if(it != session->request->header.end()) {
          // 从连接集合中移除该连接
          {
            std::unique_lock<std::mutex> lock(*connections_mutex);
            auto it = connections->find(session->connection.get());
            if(it != connections->end())
              connections->erase(it);
          }

          on_upgrade(session->connection->socket, session->request);
          return;
        }
      }
      // 查找路径与方法的匹配项，并调用 write
      for(auto &regex_method : resource) {
        auto it = regex_method.second.find(session->request->method);
        if(it != regex_method.second.end()) {
          regex::smatch sm_res;
          if(regex::regex_match(session->request->path, sm_res, regex_method.first)) {
            session->request->path_match = std::move(sm_res);
            write(session, it->second);
            return;
          }
        }
      }
      auto it = default_resource.find(session->request->method);
      if(it != default_resource.end())
        write(session, it->second);
    }

    void write(const std::shared_ptr<Session> &session,
               std::function<void(std::shared_ptr<typename ServerBase<socket_type>::Response>, std::shared_ptr<typename ServerBase<socket_type>::Request>)> &resource_function) {
      session->connection->set_timeout(config.timeout_content);
      auto response = std::shared_ptr<Response>(new Response(session, config.timeout_content), [this](Response *response_ptr) {
        auto response = std::shared_ptr<Response>(response_ptr);
        // 已发送过（handler 手动 send / 异步 handler 手动 send）→ 不重复发送；
        // 未发送（同步 handler 依赖自动发送 / 异步 handler 忘 send 的兜底）→ 自动发送。
        if(response->sent_.load(std::memory_order_acquire))
          return;
        response->send([this, response](const error_code &ec) {
          if(!ec) {
            if(response->close_connection_after_response)
              return;

            auto range = response->session->request->header.equal_range("Connection");
            for(auto it = range.first; it != range.second; it++) {
              if(case_insensitive_equal(it->second, "close"))
                return;
              else if(case_insensitive_equal(it->second, "keep-alive")) {
                auto new_session = std::make_shared<Session>(this->config.max_request_streambuf_size, response->session->connection);
                this->read(new_session);
                return;
              }
            }
            if(response->session->request->http_version >= "1.1") {
              auto new_session = std::make_shared<Session>(this->config.max_request_streambuf_size, response->session->connection);
              this->read(new_session);
              return;
            }
          }
          else if(this->on_error)
            this->on_error(response->session->request, ec);
        });
      });

      // trace_id：优先沿用请求头 X-Trace-Id（合法十六进制），否则生成新的；
      // 同步写入请求与响应对象，handler 及其异步回调发送时都能读取/回写。
      std::string trace_id = gb::trace::Generate();
      auto trace_it = session->request->header.find(gb::trace::kHeaderName);
      if(trace_it != session->request->header.end())
        trace_id = gb::trace::NormalizeOrGenerate(trace_it->second);
      session->request->trace_id_ = trace_id;
      response->trace_id_ = trace_id;
      gb::trace::ScopedTrace trace_scope(trace_id);

      try {
        resource_function(response, session->request);
      }
      catch(const std::exception &) {
        if(on_error)
          on_error(session->request, make_error_code::make_error_code(errc::operation_canceled));
        return;
      }
    }
  };

  template <class socket_type>
  class Server : public ServerBase<socket_type> {};

  using HTTP = asio::ip::tcp::socket;

  template <>
  class Server<HTTP> : public ServerBase<HTTP> {
  public:
    Server() noexcept : ServerBase<HTTP>::ServerBase(80) {}

  protected:
    void accept() override {
      auto connection = create_connection(connection_io_context());

      acceptor->async_accept(*connection->socket, [this, connection](const error_code &ec) {
        auto lock = connection->handler_runner->continue_lock();
        if(!lock)
          return;

        // 立即开始接受新连接（除非 io_context 已停止）
        if(ec != asio::error::operation_aborted)
          this->accept();

        auto session = std::make_shared<Session>(config.max_request_streambuf_size, connection);

        if(!ec) {
          asio::ip::tcp::no_delay option(true);
          error_code ec;
          session->connection->socket->set_option(option, ec);

          this->read(session);
        }
        else if(this->on_error)
          this->on_error(session->request, ec);
      });
    }
  };
} // namespace gb::http
} // export
