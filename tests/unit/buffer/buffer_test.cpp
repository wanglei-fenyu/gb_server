#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <condition_variable>
#include <cstddef>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <vector>
#include <asio.hpp>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string_view>
#include <thread>
#include <climits>
#include <map>
#include <iostream>
#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdarg>
#include <string.h>
#include <asio/ssl.hpp>
#include <asio/steady_timer.hpp>
#include <ikcp.h>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <concurrentqueue.h>
#include <optional>
#include <unordered_map>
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
#include <memory>
#include <string>
#include <cstdint>

import gb.base.buffer;
import gb.test.common;

// ============================================================================
// tests/unit/buffer/buffer_test.cpp — ReadBuffer / WriteBuffer 单元测试
// ============================================================================



using namespace testutil;

namespace
{

gb::ReadBufferPtr ToReadBuffer(gb::WriteBuffer& wb)
{
    auto rb = std::make_shared<gb::ReadBuffer>();
    wb.SwapOut(rb.get());
    return rb;
}

} // namespace

TEST_CASE("buffer: WriteBuffer/ReadBuffer 基本读写往返", "[unit][buffer]")
{
    gb::WriteBuffer wb;
    const std::string data = "abcdefghijklmnopqrstuvwxyz";
    REQUIRE(wb.Append(data));
    REQUIRE(wb.ByteCount() == static_cast<int64_t>(data.size()));
    REQUIRE(wb.BlockCount() >= 1);
    REQUIRE(wb.TotalCapacity() >= static_cast<int64_t>(data.size()));

    auto rb = ToReadBuffer(wb);
    REQUIRE(wb.ByteCount() == 0); // SwapOut 后 WriteBuffer 复位
    REQUIRE(wb.BlockCount() == 0);

    REQUIRE(rb->TotalCount() == static_cast<int64_t>(data.size()));
    REQUIRE(rb->ToString() == data);
}

TEST_CASE("buffer: 空 WriteBuffer 行为安全", "[unit][buffer]")
{
    gb::WriteBuffer wb;
    REQUIRE(wb.ByteCount() == 0);
    REQUIRE(wb.BlockCount() == 0);
    REQUIRE(wb.Append("", 0));

    auto rb = ToReadBuffer(wb);
    REQUIRE(rb->TotalCount() == 0);
    REQUIRE(rb->ToString().empty());

    const void* p = nullptr;
    int size = 0;
    REQUIRE_FALSE(rb->Next(&p, &size));
}

TEST_CASE("buffer: WriteBuffer 多块扩展与 Reserve/SetData", "[unit][buffer]")
{
    gb::WriteBuffer wb;

    // 预留头部空间，写入 body 后再回填
    const int64_t head = wb.Reserve(8);
    REQUIRE(head == 0);

    const std::string body = RandomBytes(200 * 1024, 0x1234); // 超过 64KB 单块，强制跨块
    REQUIRE(wb.Append(body));
    REQUIRE(wb.ByteCount() == 8 + static_cast<int64_t>(body.size()));

    const char magic[8] = {'H', 'E', 'A', 'D', 'E', 'R', '0', '1'};
    wb.SetData(head, magic, 8);

    auto rb = ToReadBuffer(wb);
    REQUIRE(rb->TotalCount() == 8 + static_cast<int64_t>(body.size()));
    REQUIRE(rb->BlockCount() >= 2);

    const std::string expected = std::string(magic, 8) + body;
    REQUIRE(rb->ToString() == expected);
}

TEST_CASE("buffer: ReadBuffer Next / BackUp / Skip / ByteCount", "[unit][buffer]")
{
    gb::WriteBuffer wb;
    const std::string data = "0123456789";
    wb.Append(data);
    auto rb = ToReadBuffer(wb);

    const void* p = nullptr;
    int size = 0;

    REQUIRE(rb->Next(&p, &size));
    REQUIRE(size == static_cast<int>(data.size()));
    REQUIRE(rb->ByteCount() == 10);

    // 退回 4 字节，再读应只剩 "456789" 部分可续
    rb->BackUp(4);
    REQUIRE(rb->ByteCount() == 6);

    REQUIRE(rb->Next(&p, &size));
    REQUIRE(size == 4);
    REQUIRE(std::string(static_cast<const char*>(p), size) == "6789");

    REQUIRE_FALSE(rb->Next(&p, &size));

    // ToString 总是返回完整内容，不受读取游标影响
    REQUIRE(rb->ToString() == data);

    // Skip：在全新的 ReadBuffer 上验证
    gb::WriteBuffer wb2;
    wb2.Append(data);
    auto rb2 = ToReadBuffer(wb2);
    REQUIRE(rb2->Skip(0));
    REQUIRE(rb2->Skip(6));
    REQUIRE(rb2->ByteCount() == 6);
    REQUIRE(rb2->Next(&p, &size));
    REQUIRE(size == 4);
    REQUIRE(std::string(static_cast<const char*>(p), size) == "6789");
}

TEST_CASE("buffer: Append(ReadBuffer*) 共享引用", "[unit][buffer]")
{
    gb::WriteBuffer wb1;
    wb1.Append("hello ");
    auto rb1 = ToReadBuffer(wb1);

    gb::WriteBuffer wb2;
    wb2.Append("world");
    auto rb2 = ToReadBuffer(wb2);

    rb2->Append(rb1.get());
    REQUIRE(rb2->TotalCount() == 11);
    REQUIRE(rb2->ToString() == "worldhello ");
}
