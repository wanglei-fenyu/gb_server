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
#include <algorithm>
#include <array>
#include <initializer_list>
#include <asio/ssl.hpp>
#include <asio/steady_timer.hpp>
#include <cstring>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <lua.hpp>
#include <sol/sol.hpp>
#include <climits>
#include <iostream>
#include <memory_resource>
#include <queue>
#include <cctype>
#include <charconv>
#include <cstdarg>
#include <cstdio>
#include <tuple>
#include <csignal>
#include <set>
#include <string.h>
#include <deque>
#include <ikcp.h>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <cstdlib>
#include <math.h>
#include <list>
#include <system_error>
#include <cassert>
#include <shared_mutex>
#include <source_location>

import gb.base.log;
import gb.server.scene.app;

int main(int argc, char* argv[])
{
    SceneApp app(argc, argv);
    if (app.Init() != 0)
    {
        gb::log::Error(std::source_location::current(), "scene_server: Init failed, exit");
        return 1;
    }
    app.Run();
    return 0;
}
