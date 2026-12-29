// ============================================================================
// gb.net.io : pack — PackBuffer 打包辅助
// ============================================================================
module;
#include <tuple>
#include <utility>
#include <vector>
#include <source_location>
#include <cstdint>
#include <google/protobuf/io/zero_copy_stream_impl.h>

export module gb.net.io : pack;
import gb.base.buffer;
import gb.base.define;
import gb.base.log;
import gb.base.msgpack;
import gb.net.base;
import gb.net.stream;
import gb.base.proto_fwd;
import :protocol;
export {
namespace gb
{

template<typename ...Args>
ReadBufferPtr PackBuffer(Args& ...args)
{
    std::tuple<Args...> tu = std::forward_as_tuple(args...); // Args& 重载：保持左值，避免意外移动实参
    ReadBufferPtr       read_buffer(new ReadBuffer());
    WriteBuffer         write_buffer;
    if constexpr (1 == sizeof...(Args))
    {
        auto& arg = std::get<0>(tu);
        if constexpr (std::is_base_of_v<google::protobuf::Message, typename std::decay_t<std::remove_pointer_t<std::decay_t<std::tuple_element_t<0, decltype(tu)>>>>>)
        {
            if constexpr (std::is_pointer_v<typename std::decay_t<std::tuple_element_t<0, decltype(tu)>>>)
            {
                arg->SerializeToZeroCopyStream(&write_buffer);
            }
            else
            {
                arg.SerializeToZeroCopyStream(&write_buffer);
            }
        }
        else if constexpr (std::is_same_v<ReadBufferPtr,typename std::decay_t<std::remove_pointer_t<std::decay_t<std::tuple_element_t<0, decltype(tu)>>>>>)
		{
			return arg;
		}
        else
        {
            std::vector<uint8_t> data = gb::msgpack::pack(arg); // 左值实参不可被移动
			if (!data.empty())
			{
                write_buffer.Append((char*)data.data(), (int)data.size());
			}

        }
    }
    else
    {
        std::vector<uint8_t> data = gb::msgpack::pack(std::move(tu));
        if (!data.empty())
        {
            write_buffer.Append((char*)data.data(), (int)data.size());
        }
    }

    write_buffer.SwapOut(read_buffer.get());
    return read_buffer;

}

template<typename ...Args>
ReadBufferPtr PackBuffer(Args&& ...args)
{
    std::tuple<Args &&...> tu = std::forward_as_tuple(std::forward<Args>(args)...);
    ReadBufferPtr       read_buffer(new ReadBuffer());
    WriteBuffer         write_buffer;
    if constexpr (1 == sizeof...(Args))
    {
        auto& arg = std::get<0>(tu);
        if constexpr (std::is_base_of_v<google::protobuf::Message, typename std::decay_t<std::remove_pointer_t<std::decay_t<std::tuple_element_t<0, decltype(tu)>>>>>)
        {
            if constexpr (std::is_pointer_v<typename std::decay_t<std::tuple_element_t<0, decltype(tu)>>>)
            {
                arg->SerializeToZeroCopyStream(&write_buffer);
            }
            else
            {
                arg.SerializeToZeroCopyStream(&write_buffer);
            }
        }
		else if constexpr (std::is_same_v<ReadBufferPtr,typename std::decay_t<std::remove_pointer_t<std::decay_t<std::tuple_element_t<0, decltype(tu)>>>>>)
		{
			return arg;
		}
        else
        {
            std::vector<uint8_t> data = msgpack::pack(std::forward<typename std::decay_t<std::tuple_element_t<0, decltype(tu)>>>(arg));
			if (!data.empty())
			{
                write_buffer.Append((char*)data.data(), (int)data.size());
			}

        }
    }
    else
    {
        std::vector<uint8_t> data = msgpack::pack(std::move(tu));
        if (!data.empty())
        {
            write_buffer.Append((char*)data.data(), (int)data.size());
        }
    }

    write_buffer.SwapOut(read_buffer.get());
    return read_buffer;

}



}
} // export
