#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <vector>
#include <asio.hpp>
#include <asio/ssl.hpp>
#include <asio/steady_timer.hpp>
#include <algorithm>
#include <string_view>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <functional>
#include <concurrentqueue.h>
#include <map>
#include <atomic>
#include <optional>
#include <unordered_map>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <thread>
#include <climits>
#include <iostream>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdarg>
#include <string.h>
#include <ikcp.h>
#include <spdlog/spdlog.h>
#include <source_location>
#include <utility>
#include <sol/sol.hpp>
#include <math.h>
#include <list>
#include <set>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <unordered_set>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <memory>
#include <string>
#include <cstring>
#include <cstdint>

import gb.base.buffer;
import gb.net.io;
import gb.test.common;

// ============================================================================
// tests/unit/network/protocol_test.cpp — 协议头校验 / ReadMeta 边界测试
// ============================================================================



using namespace testutil;

namespace
{

/// 通过 WriteBuffer → ReadBuffer 构造输入流（内存来自 TranBufPool，可安全释放）。
gb::ReadBufferPtr MakeReadBuffer(const std::string& bytes)
{
    gb::WriteBuffer wb;
    if (!bytes.empty())
        wb.Append(bytes.data(), static_cast<int>(bytes.size()));
    auto rb = std::make_shared<gb::ReadBuffer>();
    wb.SwapOut(rb.get());
    return rb;
}

gb::Meta SampleMeta()
{
    gb::Meta m{};
    m.mode           = gb::MsgMode::Request;
    m.user_unique_id = 0x1122334455667788ULL;
    m.type           = 1001;
    m.compress_type  = CompressTypeGzip;
    m.method         = 42;
    m.sequence       = 99;
    return m;
}

} // namespace

// ============================================================================
// ValidateMessageHeader — 合法
// ============================================================================
TEST_CASE("protocol: 合法消息头通过校验", "[unit][protocol]")
{
    const char* reason = nullptr;

    SECTION("标准 meta + data")
    {
        auto h = ValidHeader(sizeof(gb::Meta), 128);
        REQUIRE(gb::ValidateMessageHeader(h, &reason));
    }

    SECTION("meta_size 为 0 的纯数据帧（传输层允许）")
    {
        REQUIRE(gb::ValidateMessageHeader(ValidHeader(0, 64)));
        REQUIRE(gb::ValidateMessageHeader(ValidHeader(0, 1)));
    }

    SECTION("边界值恰好等于上限")
    {
        REQUIRE(gb::ValidateMessageHeader(
            ValidHeader(static_cast<int32_t>(gb::MESSAGE_MAX_META_SIZE), 0)));
        REQUIRE(gb::ValidateMessageHeader(
            ValidHeader(1, static_cast<int64_t>(gb::MESSAGE_MAX_MESSAGE_SIZE) - 1)));
    }
}

// ============================================================================
// ValidateMessageHeader — 非法
// ============================================================================
TEST_CASE("protocol: 非法消息头被拒绝并给出原因", "[unit][protocol]")
{
    const char* reason = nullptr;

    SECTION("错误魔数")
    {
        auto h = ValidHeader(sizeof(gb::Meta), 32);
        h.magic_str_value = 0xDEADBEEF;
        REQUIRE_FALSE(gb::ValidateMessageHeader(h, &reason));
        REQUIRE(reason != nullptr);
        REQUIRE(std::string(reason) == "magic mismatch");
    }

    SECTION("负 meta_size")
    {
        auto h = gb::MessageHeader{};
        h.meta_size = -24;
        h.data_size = 100;
        h.message_size = 76;
        REQUIRE_FALSE(gb::ValidateMessageHeader(h, &reason));
        REQUIRE(std::string(reason) == "negative or zero size");
    }

    SECTION("负 data_size")
    {
        auto h = gb::MessageHeader{};
        h.meta_size = 24;
        h.data_size = -100;
        h.message_size = 24;
        REQUIRE_FALSE(gb::ValidateMessageHeader(h, &reason));
    }

    SECTION("零 / 负 message_size")
    {
        auto h = gb::MessageHeader{};
        h.message_size = 0;
        REQUIRE_FALSE(gb::ValidateMessageHeader(h));
        h.message_size = -24;
        REQUIRE_FALSE(gb::ValidateMessageHeader(h));
    }

    SECTION("meta_size 超过 1KB 上限")
    {
        auto h = gb::MessageHeader{};
        h.meta_size = static_cast<int32_t>(gb::MESSAGE_MAX_META_SIZE + 1);
        h.data_size = 0;
        h.message_size = h.meta_size;
        REQUIRE_FALSE(gb::ValidateMessageHeader(h, &reason));
        REQUIRE(std::string(reason) == "meta_size exceeds limit");
    }

    SECTION("message_size 超过 16MB 上限")
    {
        auto h = gb::MessageHeader{};
        h.meta_size = 0;
        h.data_size = gb::MESSAGE_MAX_MESSAGE_SIZE + 1;
        h.message_size = gb::MESSAGE_MAX_MESSAGE_SIZE + 1;
        REQUIRE_FALSE(gb::ValidateMessageHeader(h, &reason));
        REQUIRE(std::string(reason) == "message_size exceeds limit");
    }

    SECTION("data_size + meta_size 超过上限（防整数溢出）")
    {
        auto h = gb::MessageHeader{};
        h.meta_size = static_cast<int32_t>(gb::MESSAGE_MAX_META_SIZE);
        h.data_size = gb::MESSAGE_MAX_MESSAGE_SIZE; // 合计超过上限
        h.message_size = h.meta_size + h.data_size;
        REQUIRE_FALSE(gb::ValidateMessageHeader(h, &reason));
    }

    SECTION("meta_size + data_size 与 message_size 不一致")
    {
        auto h = ValidHeader(24, 10);
        h.message_size = 24;
        REQUIRE_FALSE(gb::ValidateMessageHeader(h, &reason));
        REQUIRE(std::string(reason) == "size mismatch");
    }
}

// ============================================================================
// ReadMeta — 合法路径
// ============================================================================
TEST_CASE("protocol: ReadMeta 正确读取并保留后续数据", "[unit][protocol]")
{
    const gb::Meta src = SampleMeta();
    const std::string meta_bytes = MakeMetaBytes(src);
    const std::string payload = "hello-payload";

    auto rb = MakeReadBuffer(meta_bytes + payload);
    REQUIRE(rb->TotalCount() == static_cast<int64_t>(meta_bytes.size() + payload.size()));

    gb::Meta out{};
    REQUIRE(gb::ReadMeta(rb.get(), out, sizeof(gb::Meta)));
    REQUIRE(std::memcmp(&out, &src, sizeof(gb::Meta)) == 0);

    // BackUp 之后 payload 必须仍可完整读出
    const void* data = nullptr;
    int size = 0;
    REQUIRE(rb->Next(&data, &size));
    REQUIRE(size == static_cast<int>(payload.size()));
    REQUIRE(std::string(static_cast<const char*>(data), size) == payload);
    REQUIRE(rb->ByteCount() == static_cast<int64_t>(meta_bytes.size() + payload.size()));
}

TEST_CASE("protocol: ReadMeta 在 meta 与 payload 位于不同数据块时也正确", "[unit][protocol]")
{
    // 两个独立 WriteBuffer 分块拼接，模拟网络层两次 read_some 的数据块
    const gb::Meta src = SampleMeta();
    const std::string meta_bytes = MakeMetaBytes(src);

    gb::WriteBuffer wb1;
    wb1.Append(meta_bytes.data(), static_cast<int>(meta_bytes.size()));
    gb::WriteBuffer wb2;
    const std::string payload = "second-block-payload";
    wb2.Append(payload.data(), static_cast<int>(payload.size()));

    auto rb = std::make_shared<gb::ReadBuffer>();
    wb1.SwapOut(rb.get());
    wb2.SwapOut(rb.get());

    gb::Meta out{};
    REQUIRE(gb::ReadMeta(rb.get(), out, sizeof(gb::Meta)));
    REQUIRE(std::memcmp(&out, &src, sizeof(gb::Meta)) == 0);

    const void* data = nullptr;
    int size = 0;
    REQUIRE(rb->Next(&data, &size));
    REQUIRE(std::string(static_cast<const char*>(data), size) == payload);
}

// ============================================================================
// ReadMeta — 非法路径
// ============================================================================
TEST_CASE("protocol: ReadMeta 拒绝非法 meta_size 与不足数据", "[unit][protocol]")
{
    const gb::Meta src = SampleMeta();
    const std::string meta_bytes = MakeMetaBytes(src);

    SECTION("输入流为空指针")
    {
        gb::Meta out{};
        REQUIRE_FALSE(gb::ReadMeta(nullptr, out, sizeof(gb::Meta)));
    }

    SECTION("meta_size 为 0")
    {
        auto rb = MakeReadBuffer(meta_bytes);
        gb::Meta out{};
        REQUIRE_FALSE(gb::ReadMeta(rb.get(), out, 0));
    }

    SECTION("meta_size 偏大（sizeof + 1）")
    {
        auto rb = MakeReadBuffer(meta_bytes + "extra-byte");
        gb::Meta out{};
        REQUIRE_FALSE(gb::ReadMeta(rb.get(), out, sizeof(gb::Meta) + 1));
    }

    SECTION("meta_size 远超结构体大小（典型恶意包 4096）")
    {
        auto rb = MakeReadBuffer(std::string(4096, '\0'));
        gb::Meta out{};
        REQUIRE_FALSE(gb::ReadMeta(rb.get(), out, 4096));
    }

    SECTION("buffer 为空")
    {
        auto rb = std::make_shared<gb::ReadBuffer>();
        gb::Meta out{};
        REQUIRE_FALSE(gb::ReadMeta(rb.get(), out, sizeof(gb::Meta)));
    }

    SECTION("数据不足一个 Meta")
    {
        auto rb = MakeReadBuffer(meta_bytes.substr(0, sizeof(gb::Meta) - 4));
        gb::Meta out{};
        REQUIRE_FALSE(gb::ReadMeta(rb.get(), out, sizeof(gb::Meta)));
    }
}

TEST_CASE("protocol: Meta 为紧凑布局", "[unit][protocol]")
{
    REQUIRE(gb::kMetaWireSize == 1 + 8 + 4 + 1 + 8 + 8); // 固定 30 字节头
    REQUIRE(sizeof(gb::Meta) == 30);
    REQUIRE(sizeof(gb::Meta) == gb::kMetaWireSize);
    REQUIRE(sizeof(gb::MessageHeader) == 24);
}
