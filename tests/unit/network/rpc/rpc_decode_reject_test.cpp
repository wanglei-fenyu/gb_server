// RPC / Net 处理器解码边界：畸形参数必须“拒绝调用”，绝不能按默认参数执行 handler。
#include <catch2/catch_test_macros.hpp>
#include <algorithm>
#include <cstdint>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <asio.hpp>
#include <asio/error.hpp>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <sol/sol.hpp>
#include <lua.hpp>

#include "game/game_client.pb.h"

import gb.base.buffer;
import gb.net.base;
import gb.net.io;
import gb.runtime.network;
import gb.contracts;

namespace
{
gb::Meta MakeMeta(uint32_t type, CompressType compress_type, uint64_t uid = 1, uint64_t seq = 1)
{
    gb::Meta m{};
    m.mode           = gb::MsgMode::Msg;
    m.user_unique_id = uid;
    m.type           = type;
    m.compress_type  = compress_type;
    m.sequence       = seq;
    return m;
}

/// 组装 [30B Meta][body] 并把读游标停在 body 起点。
gb::ReadBufferPtr MakeFrame(const gb::Meta& meta, const std::string& body)
{
    gb::WriteBuffer wb;
    wb.Append(reinterpret_cast<const char*>(&meta), sizeof(meta));
    if (!body.empty())
        wb.Append(body.data(), static_cast<int>(body.size()));
    auto rb = std::make_shared<gb::ReadBuffer>();
    wb.SwapOut(rb.get());
    gb::Meta parsed{};
    REQUIRE(gb::ReadMeta(rb.get(), parsed, sizeof(gb::Meta)));
    return rb;
}

std::string Gzip(const std::string& in)
{
    gb::WriteBuffer compressed;
    {
        std::unique_ptr<gb::AbstractCompressedOutputStream> os(
            gb::get_compressed_output_stream(&compressed, CompressType::CompressTypeGzip, 1));
        REQUIRE(os != nullptr);
        size_t off = 0;
        while (off < in.size())
        {
            void* data = nullptr;
            int   size = 0;
            REQUIRE(os->Next(&data, &size));
            const size_t take = std::min<size_t>(static_cast<size_t>(size), in.size() - off);
            std::memcpy(data, in.data() + off, take);
            if (take < static_cast<size_t>(size))
                os->BackUp(size - static_cast<int>(take));
            off += take;
        }
        REQUIRE(os->Close());
    }
    auto rb = std::make_shared<gb::ReadBuffer>();
    compressed.SwapOut(rb.get());
    return rb->ToString();
}

std::string Lz4FrameVarint(const std::string& payload)
{
    // Session::Send(vector<uint8_t>) 的压缩内层格式：varint32(len) + payload
    std::string out;
    uint32_t    len = static_cast<uint32_t>(payload.size());
    do
    {
        uint8_t b = static_cast<uint8_t>(len & 0x7F);
        len >>= 7;
        if (len != 0)
            b |= 0x80;
        out.push_back(static_cast<char>(b));
    } while (len != 0);
    out.append(payload);
    return out;
}
} // namespace

TEST_CASE("rpc decode: MakeNetHandler 压缩 protobuf 校验失败不调用 handler", "[unit][rpc][decode]")
{
    gb::Meta    meta = MakeMeta(40001, CompressType::CompressTypeGzip);
    std::string payload;
    ClientMessage msg;
    msg.set_player_id(1);
    msg.set_payload("typed-gzip");
    msg.set_sequence(5);
    REQUIRE(msg.SerializeToString(&payload));

    // 1) 合法 gzip protobuf：正常调用 handler
    {
        int         called = 0;
        std::string got;
        auto handler = gb::MakeNetHandler([&](ClientMessage m) {
            ++called;
            got = m.payload();
        });
        const std::string gz = Gzip(payload);
        auto rb = MakeFrame(meta, gz);
        handler(nullptr, rb, meta, sizeof(gb::Meta), static_cast<int64_t>(gz.size()));
        REQUIRE(called == 1);
        REQUIRE(got == "typed-gzip");
    }

    // 2) 截断的 gzip：拒绝，handler 不被调用
    {
        int  called = 0;
        auto handler = gb::MakeNetHandler([&](ClientMessage) { ++called; });
        const std::string gz = Gzip(payload);
        auto rb = MakeFrame(meta, gz.substr(0, gz.size() - 2));
        handler(nullptr, rb, meta, sizeof(gb::Meta), static_cast<int64_t>(gz.size() - 2));
        REQUIRE(called == 0);
    }

    // 3) 声明长度与实际不符：拒绝
    {
        int  called = 0;
        auto handler = gb::MakeNetHandler([&](ClientMessage) { ++called; });
        const std::string gz = Gzip(payload);
        auto rb = MakeFrame(meta, gz);
        handler(nullptr, rb, meta, sizeof(gb::Meta), static_cast<int64_t>(gz.size()) + 7);
        REQUIRE(called == 0);
    }

    // 4) 压缩类型非法（99）：拒绝
    {
        int  called = 0;
        auto handler = gb::MakeNetHandler([&](ClientMessage) { ++called; });
        gb::Meta bad = MakeMeta(40001, static_cast<CompressType>(99));
        auto rb = MakeFrame(bad, payload);
        handler(nullptr, rb, bad, sizeof(gb::Meta), static_cast<int64_t>(payload.size()));
        REQUIRE(called == 0);
    }

    // 5) 未压缩路径保持原有行为（回归）
    {
        int  called = 0;
        auto handler = gb::MakeNetHandler([&](ClientMessage m) {
            ++called;
            REQUIRE(m.payload() == "typed-gzip");
        });
        gb::Meta plain = MakeMeta(40001, CompressType::CompressTypeNone);
        auto rb = MakeFrame(plain, payload);
        handler(nullptr, rb, plain, sizeof(gb::Meta), static_cast<int64_t>(payload.size()));
        REQUIRE(called == 1);
    }
}

TEST_CASE("rpc decode: MakeRpcHandler msgpack 参数畸形必须拒绝", "[unit][rpc][decode]")
{
    gb::Meta meta = MakeMeta(0, CompressType::CompressTypeNone);
    meta.mode     = gb::MsgMode::Request;

    // msgpack 单字符串 "hello"：0xa5 + 5 字节
    const std::string good = std::string("\xa5", 1) + "hello";
    // 保留码 0xc1（永不出现的 msgpack 字节）→ 非法
    const std::string bad = std::string("\xc1\xff", 2);
    // 截断的字符串：声明 5 字节但只有 2 字节
    const std::string truncated = std::string("\xa5he", 3);

    SECTION("合法 msgpack 参数正常调用")
    {
        std::string got;
        int         called = 0;
        auto handler = gb::MakeRpcHandler([&](gb::RpcReply, std::string s) {
            ++called;
            got = s;
        });
        auto rb = MakeFrame(meta, good);
        handler(nullptr, rb, meta, sizeof(gb::Meta), static_cast<int64_t>(good.size()));
        REQUIRE(called == 1);
        REQUIRE(got == "hello");
    }

    SECTION("非法 msgpack 字节不调用 handler")
    {
        int  called = 0;
        auto handler = gb::MakeRpcHandler([&](gb::RpcReply, std::string s) {
            ++called;
            (void)s;
        });
        auto rb = MakeFrame(meta, bad);
        handler(nullptr, rb, meta, sizeof(gb::Meta), static_cast<int64_t>(bad.size()));
        REQUIRE(called == 0);
    }

    SECTION("截断 msgpack 参数不按默认值调用 handler")
    {
        int  called = 0;
        auto handler = gb::MakeRpcHandler([&](gb::RpcReply, std::string s) {
            ++called;
            (void)s;
        });
        auto rb = MakeFrame(meta, truncated);
        handler(nullptr, rb, meta, sizeof(gb::Meta), static_cast<int64_t>(truncated.size()));
        REQUIRE(called == 0);
    }

    SECTION("无 RpcReply 的多参数 msgpack：下降为非法/截断时同样拒绝")
    {
        int  called = 0;
        auto handler = gb::MakeRpcHandler([&](int a, std::string s) {
            ++called;
            (void)a;
            (void)s;
        });
        auto rb = MakeFrame(meta, bad);
        handler(nullptr, rb, meta, sizeof(gb::Meta), static_cast<int64_t>(bad.size()));
        REQUIRE(called == 0);
    }
}

TEST_CASE("rpc decode: MakeRpcHandler 压缩 msgpack（LZ4 帧）校验与解码", "[unit][rpc][decode]")
{
    gb::Meta meta = MakeMeta(0, CompressType::CompressTypeLZ4);
    meta.mode     = gb::MsgMode::Request;

    const std::string inner = Lz4FrameVarint(std::string("\xa5", 1) + "hello");
    // 用 LZ4 压缩整段 inner（与 Session::Send(vector) 一致）
    std::string compressed;
    {
        gb::WriteBuffer wb;
        std::unique_ptr<gb::AbstractCompressedOutputStream> os(
            gb::get_compressed_output_stream(&wb, CompressType::CompressTypeLZ4, 1));
        REQUIRE(os != nullptr);
        size_t off = 0;
        while (off < inner.size())
        {
            void* data = nullptr;
            int   size = 0;
            REQUIRE(os->Next(&data, &size));
            const size_t take = std::min<size_t>(static_cast<size_t>(size), inner.size() - off);
            std::memcpy(data, inner.data() + off, take);
            if (take < static_cast<size_t>(size))
                os->BackUp(size - static_cast<int>(take));
            off += take;
        }
        REQUIRE(os->Close());
        auto rb = std::make_shared<gb::ReadBuffer>();
        wb.SwapOut(rb.get());
        compressed = rb->ToString();
    }

    SECTION("完整压缩帧正确解出参数")
    {
        std::string got;
        int         called = 0;
        auto handler = gb::MakeRpcHandler([&](gb::RpcReply, std::string s) {
            ++called;
            got = s;
        });
        auto rb = MakeFrame(meta, compressed);
        handler(nullptr, rb, meta, sizeof(gb::Meta), static_cast<int64_t>(compressed.size()));
        REQUIRE(called == 1);
        REQUIRE(got == "hello");
    }

    SECTION("截断的压缩帧不调用 handler")
    {
        int  called = 0;
        auto handler = gb::MakeRpcHandler([&](gb::RpcReply, std::string s) {
            ++called;
            (void)s;
        });
        const std::string cut = compressed.substr(0, compressed.size() - 1);
        auto rb = MakeFrame(meta, cut);
        handler(nullptr, rb, meta, sizeof(gb::Meta), static_cast<int64_t>(cut.size()));
        REQUIRE(called == 0);
    }

    SECTION("压缩帧内层长度前缀与实际字节不符时拒绝")
    {
        int  called = 0;
        auto handler = gb::MakeRpcHandler([&](gb::RpcReply, std::string s) {
            ++called;
            (void)s;
        });
        // 内层末尾多一个字节 → 尾随垃圾
        const std::string inner_bad = inner + "X";
        gb::WriteBuffer wb;
        std::unique_ptr<gb::AbstractCompressedOutputStream> os(
            gb::get_compressed_output_stream(&wb, CompressType::CompressTypeLZ4, 1));
        REQUIRE(os != nullptr);
        size_t off = 0;
        while (off < inner_bad.size())
        {
            void* data = nullptr;
            int   size = 0;
            REQUIRE(os->Next(&data, &size));
            const size_t take = std::min<size_t>(static_cast<size_t>(size), inner_bad.size() - off);
            std::memcpy(data, inner_bad.data() + off, take);
            if (take < static_cast<size_t>(size))
                os->BackUp(size - static_cast<int>(take));
            off += take;
        }
        REQUIRE(os->Close());
        auto rb_comp = std::make_shared<gb::ReadBuffer>();
        wb.SwapOut(rb_comp.get());
        const std::string bad_comp = rb_comp->ToString();
        auto rb = MakeFrame(meta, bad_comp);
        handler(nullptr, rb, meta, sizeof(gb::Meta), static_cast<int64_t>(bad_comp.size()));
        REQUIRE(called == 0);
    }
}

TEST_CASE("rpc decode: MakeRpcHandler 压缩 protobuf 参数（gzip）", "[unit][rpc][decode]")
{
    gb::Meta meta = MakeMeta(0, CompressType::CompressTypeGzip);
    meta.mode     = gb::MsgMode::Request;

    ClientMessage msg;
    msg.set_player_id(9);
    msg.set_payload("compressed-proto-arg");
    std::string raw;
    REQUIRE(msg.SerializeToString(&raw));

    SECTION("合法 gzip protobuf 参数可解析")
    {
        std::string payload;
        int         called = 0;
        auto handler = gb::MakeRpcHandler([&](gb::RpcReply, ClientMessage m) {
            ++called;
            payload = m.payload();
        });
        const std::string gz = Gzip(raw);
        auto rb = MakeFrame(meta, gz);
        handler(nullptr, rb, meta, sizeof(gb::Meta), static_cast<int64_t>(gz.size()));
        REQUIRE(called == 1);
        REQUIRE(payload == "compressed-proto-arg");
    }

    SECTION("损坏的 gzip protobuf 参数被拒绝")
    {
        int  called = 0;
        auto handler = gb::MakeRpcHandler([&](gb::RpcReply, ClientMessage) { ++called; });
        std::string gz = Gzip(raw);
        gz[gz.size() / 2] ^= 0x5A;
        auto rb = MakeFrame(meta, gz);
        handler(nullptr, rb, meta, sizeof(gb::Meta), static_cast<int64_t>(gz.size()));
        REQUIRE(called == 0);
    }
}
