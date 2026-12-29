module;
#include <cctype>
#include <string>

#include <memory>
#include <utility>
#include <sol/sol.hpp>
#include <asio.hpp>
#include <asio/error.hpp>
#include <async_simple/coro/Lazy.h>
#include <lua.hpp>
#include <atomic>
#include <coroutine>
#include <functional>
#include <optional>
#include <type_traits>
#include <limits>
#include <mutex>
#include <random>
#include <unordered_set>
#include <vector>
#include <asio/steady_timer.hpp>
#include <string_view>
#include <asio/ssl.hpp>
#include <cstdint>
#include <cstdlib>
#include <unordered_map>
module gb.runtime.http;
import gb.base.log;
import gb.base.trace;
import gb.contracts;
import gb.net.base;
import gb.net.http;
import gb.runtime.network;
import gb.runtime.worker;
import gb.script.core;
namespace {

using CaseInsensitiveMultimap = gb::http::CaseInsensitiveMultimap;

// Lua 传状态码：数字（200）或字符串（"200 OK"）→ StatusCode
gb::http::StatusCode ToStatusCode(sol::object status)
{
    if (status.is<int>())
        return static_cast<gb::http::StatusCode>(status.as<int>());
    if (status.is<std::string>())
    {
        auto s  = status.as<std::string>();
        auto sp = s.find(' ');
        try
        {
            return static_cast<gb::http::StatusCode>(std::stoi(s.substr(0, sp)));
        }
        catch (...)
        {
            return gb::http::StatusCode::success_ok;
        }
    }
    return gb::http::StatusCode::success_ok;
}

template <class socket_type>
void RegisterBridgeLua(std::shared_ptr<Script>& scriptPtr, const char* table_name, bool is_ssl)
{
    using Bridge     = gb::http::HttpLuaBridge<socket_type>;
    using ServerType = gb::http::Server<socket_type>;
    using Response   = typename ServerType::Response;
    using Request    = typename ServerType::Request;

    auto http = scriptPtr->create_table(table_name);

    const char* res_name = is_ssl ? "HttpsResponse" : "HttpResponse";
    const char* req_name = is_ssl ? "HttpsRequest" : "HttpRequest";

    // Response：write / send / set_async / size
    scriptPtr->new_usertype<Response>(res_name,
        "write", [](Response& self, sol::object status, sol::optional<std::string> content, sol::optional<sol::table> headers) {
            auto sc = ToStatusCode(status);
            CaseInsensitiveMultimap hdrs;
            if (headers)
            {
                for (auto& [k, v] : *headers)
                    hdrs.emplace(k.as<std::string>(), v.as<std::string>());
            }
            if (content)
                self.write(sc, *content, hdrs);
            else
                self.write(sc, hdrs);
        },
        "send", [](Response& self) { self.send(); },
        "set_async", [](Response& self) { self.set_async(); },
        "size", [](Response& self) { return self.size(); });

    // Request：只读访问
    scriptPtr->new_usertype<Request>(req_name,
        "method", [](Request& self) { return self.method; },
        "path", [](Request& self) { return self.path; },
        "query_string", [](Request& self) { return self.query_string; },
        "content", [](Request& self) { return self.content.string(); },
        "header", [](Request& self, const std::string& key) {
            auto range = self.header.equal_range(key);
            if (range.first == range.second)
                return std::string();
            return std::string(range.first->second);
        });

    auto bridge = &Bridge::Instance();

    auto make_register = [bridge](const std::string& method) {
        return [bridge, method](const std::string& path, sol::function func, sol::optional<sol::table> opts) {
            std::string uid;
            if (opts)
                uid = opts->get_or("uid", std::string());
            bridge->Register(method, path, std::move(func), uid);
        };
    };

    http["Get"]    = make_register("GET");
    http["Post"]   = make_register("POST");
    http["Listen"] = [bridge](const std::string& method, const std::string& path, sol::function func, sol::optional<sol::table> opts) {
        std::string uid;
        if (opts)
            uid = opts->get_or("uid", std::string());
        std::string m = method;
        for (auto& c : m)
            c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        bridge->Register(m, path, std::move(func), uid);
    };
}

} // namespace

void register_http(std::shared_ptr<Script>& scriptPtr)
{
    RegisterBridgeLua<gb::http::HTTP>(scriptPtr, "http", false);
    RegisterBridgeLua<gb::http::HTTPS>(scriptPtr, "https", true);
}

namespace gb::http
{

void ClearHttpLuaBridges()
{
    HttpLuaBridge<gb::http::HTTP>::Instance().Clear();
    HttpLuaBridge<gb::http::HTTPS>::Instance().Clear();
}

} // namespace gb::http
