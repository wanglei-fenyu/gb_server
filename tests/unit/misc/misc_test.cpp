#include "gb_base_prelude.h"
import gb.base.misc;

// ============================================================================
// tests/unit/misc/misc_test.cpp — MD5 / 端点工具 / 字符串工具 / ResPath 测试
// ============================================================================
#include "network/asio_def.h"
#include "common/test_common.h"

#include "misc/endpoint_help.h"

#include <string>
#include <vector>

using namespace testutil;

TEST_CASE("misc: MD5 已知向量与确定性", "[unit][misc]")
{
    // 标准 MD5("abc") = 900150983cd24fb0d6963f7d28e17f72
    // Hash32 返回摘要前 4 字节按大端解释的值，Hash64 返回前 8 字节
    REQUIRE(gb::md5::MD5Hash32("abc") == 0x90015098u);
    REQUIRE(gb::md5::MD5Hash32("abc", 3) == 0x90015098u);
    REQUIRE(gb::md5::MD5Hash64("abc") == 0x900150983cd24fb0ULL);

    // 与长度版本一致
    const std::string text = "The quick brown fox jumps over the lazy dog";
    REQUIRE(gb::md5::MD5Hash32(text.c_str(), static_cast<uint32_t>(text.size()))
            == gb::md5::MD5Hash32(text.c_str()));

    // 长输入（跨多个 64 字节块）与标准值一致
    // md5("a" * 640) = 944fb8598e9fdd6ef1a6d446a56b4685
    const std::string long_input(640, 'a');
    REQUIRE(gb::md5::MD5Hash32(long_input.c_str()) == 0x944fb859u);
    REQUIRE(gb::md5::MD5Hash64(long_input.c_str()) == 0x944fb8598e9fdd6eULL);

    // 不同输入结果不同，重复计算结果相同
    REQUIRE(gb::md5::MD5Hash32("abc") != gb::md5::MD5Hash32("abd"));
    REQUIRE(gb::md5::MD5Hash64("abc") != gb::md5::MD5Hash64("abcd"));
    REQUIRE(gb::md5::MD5Hash64("abc") == gb::md5::MD5Hash64("abc"));
}

TEST_CASE("misc: 端点格式化与解析", "[unit][misc]")
{
    gb::Endpoint ep(Asio::ip::make_address("127.0.0.1"), 10002);
    REQUIRE(gb::EndpointToString(ep) == "127.0.0.1:10002");
    REQUIRE(gb::HostOfEndpoint(ep) == "127.0.0.1");
    REQUIRE(gb::PortOfEndpoint(ep) == 10002);

    gb::IoService io;
    gb::Endpoint parsed;
    REQUIRE(gb::ResolveAddress(io, "127.0.0.1:54321", &parsed));
    REQUIRE(gb::HostOfEndpoint(parsed) == "127.0.0.1");
    REQUIRE(gb::PortOfEndpoint(parsed) == 54321);

    // 缺冒号的地址应解析失败
    REQUIRE_FALSE(gb::ResolveAddress(io, "127.0.0.1", &parsed));
}

TEST_CASE("misc: strutil 字符串工具", "[unit][misc]")
{
    REQUIRE(strutil::trim("  hello \t\n") == "hello");
    REQUIRE(strutil::trim("") == "");
    REQUIRE(strutil::trim("   ") == "");

    std::string s = "a,b,,c";
    std::vector<std::string> parts;
    strutil::split(s, ',', parts);
    REQUIRE(parts == std::vector<std::string>{"a", "b", "c"});

    std::string replaced = "a-b-c";
    REQUIRE(strutil::replace(replaced, "-", "_") == 2);
    REQUIRE(replaced == "a_b_c");

    REQUIRE(strutil::format("%s=%d", "x", 42) == "x=42");
}

TEST_CASE("misc: ResPath 路径拼接与规范化", "[unit][misc]")
{
    auto* res = ResPath::Instance();
    res->SetResRootPath("D:/work_space/gb_server/resource");
    REQUIRE(res->FindResPath("config/config.yml")
            == "D:/work_space/gb_server/resource/config/config.yml");
    // 开头的 / 应被去除，避免双斜杠
    REQUIRE(res->FindResPath("/config/a.xml")
            == "D:/work_space/gb_server/resource/config/a.xml");
    // 反斜杠统一转换为正斜杠
    REQUIRE(res->FindResPath("config\\b.xml")
            == "D:/work_space/gb_server/resource/config/b.xml");

    // 根目录以 / 结尾时应避免重复斜杠
    res->SetResRootPath("D:/work_space/gb_server/resource/");
    REQUIRE(res->FindResPath("x.xml") == "D:/work_space/gb_server/resource/x.xml");

    REQUIRE_FALSE(res->GetCurrentExePath().empty());
    REQUIRE_FALSE(res->GetCurrentExeDirectory().empty());
}
