module;
#include "gb_base_prelude.h"
#include <google/protobuf/message.h>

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
