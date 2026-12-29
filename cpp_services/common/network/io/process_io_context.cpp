module;
#include <google/protobuf/message.h>

#include <memory>
#include <asio.hpp>
#include <asio/error.hpp>
#include <asio/ssl.hpp>
#include <asio/steady_timer.hpp>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <functional>
#include <concurrentqueue.h>
#include <map>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <unordered_map>
module gb.net.io;
import gb.base.buffer;
import gb.base.define;
import gb.base.log;
import gb.base.msgpack;
import gb.net.base;
import gb.net.stream;
namespace gb
{

void ProcessIoContext::Set(const std::shared_ptr<IoServicePool>& pool)
{
    Storage() = pool;
}

void ProcessIoContext::Clear()
{
    Storage().reset();
}

std::shared_ptr<IoServicePool>& ProcessIoContext::Storage()
{
    static std::shared_ptr<IoServicePool> s_pool;
    return s_pool;
}

bool ProcessIoContext::HasPool()
{
    return Storage() != nullptr;
}

Asio::io_context* ProcessIoContext::TryGet()
{
    auto& pool = Storage();
    if (!pool)
        return nullptr;
    return &pool->GetIoService().second;
}

} // namespace gb
