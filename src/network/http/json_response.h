#pragma once
#include "network/http/status_code.hpp"
#include <glaze/glaze.hpp>
#include <memory>
#include <string>

namespace gb::http
{

/// 通用 JSON 应答体：{"code":0,"msg":"ok"}。
/// 字段名与顺序固定，序列化由 glaze 完成，禁止手拼 JSON 字符串。
struct ApiResponse
{
    int         code{0};
    std::string msg;
};

/// 带 data 字段的 JSON 应答体：{"code":0,"msg":"ok","data":...}。
template<typename Data>
struct DataResponse
{
    int         code{0};
    std::string msg;
    Data        data{};
};

/// 空 data 对象，序列化为 {}（用于无需返回数据的成功应答）。
struct EmptyData
{
};

/// 把应答结构体序列化为 JSON 字符串（字符串转义由 glaze 保证）。
/// 已知结构体正常不会失败；若失败返回兜底错误体，保证响应仍是合法 JSON。
template<typename T>
std::string ToJson(const T& body)
{
    std::string json;
    if (const auto ec = glz::write_json(body, json); ec)
        return R"({"code":1,"msg":"internal error"})";
    return json;
}

/// 序列化并回写 JSON 响应，统一 Content-Type 与 send()。
template<typename Response, typename Body>
void SendJson(const std::shared_ptr<Response>& res, StatusCode status, const Body& body)
{
    res->write(status, ToJson(body), {{"Content-Type", "application/json"}});
    res->send();
}

} // namespace gb::http
