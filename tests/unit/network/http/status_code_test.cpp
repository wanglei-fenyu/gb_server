#include "gb_base_prelude.h"
import gb.net.http;

// ============================================================================
// tests/unit/network/http/status_code_test.cpp — HTTP 状态码双向映射
// ============================================================================
#include "common/test_common.h"


using gb::http::StatusCode;

TEST_CASE("status_code: 常见状态码与 reason phrase", "[unit][http][status]")
{
    REQUIRE(gb::http::status_code(StatusCode::success_ok) == "200 OK");
    REQUIRE(gb::http::status_code(StatusCode::success_created) == "201 Created");
    REQUIRE(gb::http::status_code(StatusCode::success_no_content) == "204 No Content");
    REQUIRE(gb::http::status_code(StatusCode::redirection_found) == "302 Found");
    REQUIRE(gb::http::status_code(StatusCode::client_error_bad_request) == "400 Bad Request");
    REQUIRE(gb::http::status_code(StatusCode::client_error_unauthorized) == "401 Unauthorized");
    REQUIRE(gb::http::status_code(StatusCode::client_error_not_found) == "404 Not Found");
    REQUIRE(gb::http::status_code(StatusCode::client_error_too_many_requests) == "429 Too Many Requests");
    REQUIRE(gb::http::status_code(StatusCode::server_error_internal_server_error) == "500 Internal Server Error");
    REQUIRE(gb::http::status_code(StatusCode::server_error_service_unavailable) == "503 Service Unavailable");
}

TEST_CASE("status_code: 字符串反查与未知值", "[unit][http][status]")
{
    REQUIRE(gb::http::status_code(std::string("200 OK")) == StatusCode::success_ok);
    REQUIRE(gb::http::status_code(std::string("503 Service Unavailable")) == StatusCode::server_error_service_unavailable);
    REQUIRE(gb::http::status_code(std::string("418 I'm a teapot")) == StatusCode::client_error_im_a_teapot);
    REQUIRE(gb::http::status_code(std::string("999 Unknown")) == StatusCode::unknown);
    REQUIRE(gb::http::status_code(std::string("")) == StatusCode::unknown);
    REQUIRE(gb::http::status_code(StatusCode::unknown).empty());
    REQUIRE(gb::http::status_code(static_cast<StatusCode>(12345)).empty());
}

TEST_CASE("status_code: 全表双向一致且编号与 reason 前缀匹配", "[unit][http][status]")
{
    const auto& table = gb::http::status_code_strings();
    REQUIRE(table.size() > 50);
    for (const auto& [code, text] : table)
    {
        if (code == StatusCode::unknown)
            continue; // unknown 的 reason 为空串
        REQUIRE_FALSE(text.empty());
        REQUIRE(text.size() >= 4);
        REQUIRE(gb::http::status_code(code) == text);
        REQUIRE(gb::http::status_code(text) == code);
        const int numeric = static_cast<int>(code);
        REQUIRE(numeric >= 100);
        REQUIRE(numeric <= 599);
        REQUIRE(text.compare(0, 3, std::to_string(numeric)) == 0);
    }
}
