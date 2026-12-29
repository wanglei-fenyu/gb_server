#include <spdlog/spdlog.h>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <asio.hpp>
#include <asio/error.hpp>
#include <cstdint>
#include <vector>
#include <functional>
#include <type_traits>
#include <concurrentqueue.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <unordered_set>
#include <future>
#include <unordered_map>
#include <map>
#include <limits>
#include <async_simple/Executor.h>
#include <async_simple/coro/Lazy.h>
#include <coroutine>
#include <optional>
#include <etcd/KeepAlive.hpp>
#include <etcd/Response.hpp>
#include <etcd/SyncClient.hpp>
#include <etcd/Value.hpp>
#include <etcd/Watcher.hpp>
#include <etcd/v3/Transaction.hpp>
#include <tuple>
#include <async_simple/coro/FutureAwaiter.h>
#include <async_simple/Promise.h>
#include <exception>
#include <set>
#include <iostream>
#include <cmath>
#include <iomanip>
#include <istream>
#include <sstream>
#include <openssl/evp.h>
#include <openssl/md5.h>
#include <openssl/sha.h>
#include <glaze/glaze.hpp>
#include <regex>
#include <algorithm>
#include <openssl/ssl.h>
#include <nats/nats.h>
#include <array>
#include <cstring>
#include <initializer_list>
#include <asio/steady_timer.hpp>
#include <hiredis/hiredis.h>
#include <hiredis/async.h>
#include <async_simple/Future.h>
#include <asio/ssl.hpp>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <lua.hpp>
#include <sol/sol.hpp>
#include <climits>
#include <memory_resource>
#include <queue>
#include <cctype>
#include <charconv>
#include <cstdarg>
#include <cstdio>
#include <csignal>
#include <string.h>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <cstdlib>
#include <deque>
#include <math.h>
#include <list>
#include <system_error>
#include <ikcp.h>
#include <libpq-fe.h>
#include <cassert>
#include <shared_mutex>
#include <source_location>

import gb.base.log;
import gb.server.db.app;

int main(int argc, char* argv[])
{
    DbServer app(argc, argv);
    if (app.Init() != 0)
    {
        gb::log::Error(std::source_location::current(), "db_server: Init failed, exit");
        return 1;
    }
    app.Run();
    return 0;
}
