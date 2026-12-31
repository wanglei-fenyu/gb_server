module;
#include <google/protobuf/io/zero_copy_stream_impl_lite.h>

#include <string>
#include <memory>
#include <cstdint>
#include <cstring>
#include <source_location>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <google/protobuf/message.h>
#include <asio.hpp>
#include <asio/error.hpp>
#include <asio/steady_timer.hpp>
#include <async_simple/coro/Lazy.h>
#include <sol/sol.hpp>
#include <lua.hpp>
#include <tuple>
#include <type_traits>
#include <utility>
#include <functional>
#include <vector>
#include <atomic>
#include <chrono>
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
	bool ReadPayloadBytes(ReadBufferPtr buffer, int64_t data_size, std::string& out_s)
	{
		out_s.clear();
		// 载荷上限与解压上限一致：超过 16MiB 的载荷直接拒绝，避免无界分配。
		if (!buffer || data_size < 0 || data_size > static_cast<int64_t>(kMaxDecompressedBytes))
			return false;
		if (data_size == 0)
			return true;

		const size_t need = static_cast<size_t>(data_size);
		out_s.resize(need);
		size_t off = 0;
		while (off < need)
		{
			const void* data = nullptr;
			int         size = 0;
			if (!buffer->Next(&data, &size) || data == nullptr || size <= 0)
				break;
			const size_t take = std::min(static_cast<size_t>(size), need - off);
			std::memcpy(out_s.data() + off, data, take);
			off += take;
			if (take < static_cast<size_t>(size))
				buffer->BackUp(size - static_cast<int>(take));
		}
		if (off != need)
		{
			out_s.clear();
			return false;
		}
		return true;
	}

	bool GetMsgData(gb::Meta& meta, ReadBufferPtr buffer, int meta_size, int64_t data_size, std::string& out_s)
	{
		out_s.clear();
		if (meta_size < 0)
			return false;
		// Meta 已由 Dispatch/ReadMeta 消费，当前读游标即 body 起点；这里按声明长度精确读取。
		const CompressType type = static_cast<CompressType>(meta.compress_type);

		std::string raw;
		if (!ReadPayloadBytes(buffer, data_size, raw))
		{
			gb::log::Warn(std::source_location::current(), "GetMsgData: body read failed data_size={} compress_type={}",
						  data_size, static_cast<int>(type));
			return false;
		}
		if (type == CompressType::CompressTypeNone)
		{
			out_s = std::move(raw);
			return true;
		}

		// 压缩帧：必须先完整解压并通过完整性检查，才能进入业务解码。
		std::string decoded;
		const CompressionError dec = DecodeCompressedPayload(type, raw.data(), raw.size(), kMaxDecompressedBytes, decoded);
		if (dec != CompressionError::None)
		{
			gb::log::Warn(std::source_location::current(), "GetMsgData: decompress failed err={} compressed_size={} type={}",
						  static_cast<int>(dec), raw.size(), static_cast<int>(type));
			return false;
		}

		// 内层为 varint32 长度前缀 + 载荷（与 Session::Send(vector<uint8_t>) 的写法对应）。
		size_t   pos   = 0;
		uint64_t len   = 0;
		int      shift = 0;
		for (;;)
		{
			if (pos >= decoded.size() || shift >= 35)
				return false;
			const uint8_t b = static_cast<uint8_t>(decoded[pos++]);
			if (shift == 28 && (b & 0xF0u) != 0)
				return false;
			len |= static_cast<uint64_t>(b & 0x7Fu) << shift;
			if ((b & 0x80u) == 0)
				break;
			shift += 7;
		}
		if (len > kMaxDecompressedBytes || len > decoded.size() - pos)
			return false;
		// 载荷后存在多余字节说明帧长度与内容不一致，拒绝而不是截断后接受。
		if (pos + static_cast<size_t>(len) != decoded.size())
			return false;
		out_s.assign(decoded.data() + pos, static_cast<size_t>(len));
		return true;
	}

}
