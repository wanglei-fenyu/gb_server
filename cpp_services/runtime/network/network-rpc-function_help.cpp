module;
#include <google/protobuf/io/zero_copy_stream_impl_lite.h>

#include <string>
#include <memory>
#include <cstdint>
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
	void GetMsgData(gb::Meta& meta, ReadBufferPtr buffer, int meta_size, int64_t data_size, std::string& out_s)
	{
		std::string s = buffer->ToString();
		if ((CompressType)meta.compress_type == CompressType::CompressTypeNone)
		{
			out_s = s.substr(meta_size, data_size);
		}
		else
		{
			google::protobuf::io::ArrayInputStream         i(s.data() + meta_size, data_size);
			std::shared_ptr<AbstractCompressedInputStream> is(get_compressed_input_stream(&i, (CompressType)meta.compress_type));
			if (!is)
				return;
			google::protobuf::io::CodedInputStream         c(is.get());
			uint32_t                                       size = 0;
			if (!c.ReadVarint32(&size) || size > gb::kMaxDecompressedBytes)
				return;
			if (!c.ReadString(&out_s, size))
				out_s.clear();
		}
	}

}
