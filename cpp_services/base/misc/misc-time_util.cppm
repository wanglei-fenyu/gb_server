// ============================================================================
// gb.base.misc : time_util — steady_clock 时长换算
// ============================================================================
module;
#include <chrono>

export module gb.base.misc : time_util;
export {
// ============================================================================
// time_util — steady_clock 时长换算（原 CHRONO_* 宏改为函数模板）
// ============================================================================

namespace gb::time_detail
{

template <typename Duration>
inline std::chrono::seconds ToSeconds(const Duration& d)
{
    return std::chrono::duration_cast<std::chrono::seconds>(d);
}

template <typename Duration>
inline std::chrono::microseconds ToMicroseconds(const Duration& d)
{
    return std::chrono::duration_cast<std::chrono::microseconds>(d);
}

} // namespace gb::time_detail
} // export
