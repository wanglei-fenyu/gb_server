module;

#include <vector>
#include <memory>
#include <utility>
#include <cstdint>
#include <sol/sol.hpp>
#include <asio.hpp>
#include <asio/error.hpp>
#include <asio/steady_timer.hpp>
#include <async_simple/coro/Lazy.h>
#include <lua.hpp>
#include <tuple>
#include <type_traits>
#include <functional>
#include <atomic>
#include <chrono>
#include <string>
#include <unordered_map>
#include <array>
#include <mutex>
#include <unordered_set>
#include <coroutine>
#include <optional>
module gb.runtime.network;
import gb.base.buffer;
import gb.base.define;
import gb.base.log;
import gb.base.misc;
import gb.base.msgpack;
import gb.net.base;
import gb.net.io;
import gb.runtime.router;
import gb.runtime.worker;
import gb.script.core;
namespace gb
{

RpcReply::RpcReply(Meta& meta, const std::shared_ptr<Session>& session) :
    meta_(meta), session_(session)
{
    meta_.mode = MsgMode::Response;
}

RpcReply::RpcReply(Meta&& meta, const std::shared_ptr<Session>& session) :
    meta_(meta), session_(session)
{
    meta_.mode=MsgMode::Response;
}

void RpcReply::Send(const std::vector<uint8_t>& data)
{
    if (session_ && Valid())
    {
        SequenceId Id;
        Id.value = meta_.sequence;
        session_->Send(&meta_, data);
    }
}

const std::shared_ptr<Session>& RpcReply::GetSession() const
{
    return session_;
}

bool RpcReply::Valid() const
{
    return (session_ && !session_->is_closed() && session_->is_connected());
}

void RpcReply::Invoke(sol::variadic_args args)
{
    const std::vector<uint8_t> data = gb::msgpack::pack(std::move(args));
    Send(data);
}


void RpcReply::Invoke()
{
    if (!Valid())
        return;
    std::vector<uint8_t> data;
    Send(data);

}

Meta& RpcReply::GetMeta()
{
    return meta_;
}

} // namespace gb
