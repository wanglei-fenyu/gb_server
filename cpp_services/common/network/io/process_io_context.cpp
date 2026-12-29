#include "network/asio_def.h"
#include "network/io/process_io_context.h"
#include "network/io/io_service_pool.h"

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
