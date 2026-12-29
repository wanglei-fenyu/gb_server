#include "gb_base_prelude.h"
#include <glaze/glaze.hpp>
import gb.net.http;

#include <catch2/catch_test_macros.hpp>
#include <string>

/// 与 DbServer 的 GatewayData 同形（避免跨 TU 重名），用于验证 data 序列化。
/// 注意：必须定义在全局命名空间（外部链接）——glaze 反射要求类型具有外部链接。
struct JsonTestGateway
{
    std::string gateway;
};

namespace
{

/// 带特殊字符的网关地址：引号/反斜杠/换行必须被正确转义。
const std::string kTrickyGateway = "10.0.0.1:9000\"\\\n注入";

} // namespace

TEST_CASE("json_response: ApiResponse 序列化字段与顺序固定", "[unit][json]")
{
    REQUIRE(gb::http::ToJson(gb::http::ApiResponse{0, "ok"}) == R"({"code":0,"msg":"ok"})");
    REQUIRE(gb::http::ToJson(gb::http::ApiResponse{1, "internal error"}) ==
            R"({"code":1,"msg":"internal error"})");
}

TEST_CASE("json_response: DataResponse<EmptyData> 输出空 data 对象", "[unit][json]")
{
    const std::string json =
        gb::http::ToJson(gb::http::DataResponse<gb::http::EmptyData>{0, "ok", {}});
    REQUIRE(json == R"({"code":0,"msg":"ok","data":{}})");
}

TEST_CASE("json_response: 字符串经 glaze 转义，不再手拼拼接", "[unit][json]")
{
    using Resp = gb::http::DataResponse<JsonTestGateway>;
    const std::string json = gb::http::ToJson(Resp{0, "ok", JsonTestGateway{kTrickyGateway}});

    // 直接拼接原始字符串会得到非法 JSON；正确结果必须能被 glaze 解回原值。
    REQUIRE(json.find("\\\"") != std::string::npos);
    REQUIRE(json.find("\\\\") != std::string::npos);
    REQUIRE(json.find("\\n") != std::string::npos);

    auto parsed = glz::read_json<Resp>(json);
    REQUIRE(parsed.has_value());
    REQUIRE(parsed->code == 0);
    REQUIRE(parsed->msg == "ok");
    REQUIRE(parsed->data.gateway == kTrickyGateway);
}

TEST_CASE("json_response: 错误应答可被反序列化", "[unit][json]")
{
    const std::string json = gb::http::ToJson(gb::http::ApiResponse{1, "gateway not found"});
    auto parsed            = glz::read_json<gb::http::ApiResponse>(json);
    REQUIRE(parsed.has_value());
    REQUIRE(parsed->code == 1);
    REQUIRE(parsed->msg == "gateway not found");
}
