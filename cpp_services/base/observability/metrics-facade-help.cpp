module;
#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include <asio.hpp>
#include <asio/error.hpp>
module gb.base.metrics;

namespace gb::metrics
{

// 兼容入口：所有内置指标的 # HELP 已由各指标分组类在构造时登记，
// 这里只触发门面单例完成初始化（含进程级 uptime/build_info 的说明）。
void RegisterBuiltinHelp()
{
    static const bool once = []() {
        Metrics::Instance().RegisterHelp();
        return true;
    }();
    (void)once;
}

} // namespace gb::metrics
