module;
#include "gb_base_prelude.h"
#include <google/protobuf/io/zero_copy_stream_impl_lite.h>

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
			std::shared_ptr<AbstractCompressedInputStream> is(get_compressed_input_stream(&i, (CompressType)(CompressType)meta.compress_type));
			google::protobuf::io::CodedInputStream         c(is.get());
			uint32_t                                       size;
			c.ReadVarint32(&size);
			c.ReadString(&out_s, size);
		}
	}

}
