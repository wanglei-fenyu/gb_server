module;
#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include <asio.hpp>
#include <asio/error.hpp>
module gb.base.misc;

namespace gb
{

namespace
{
constexpr int kTypeShift     = Snowflake::kSequenceBits + Snowflake::kInstanceBits;
constexpr int kTimeShift     = kTypeShift + Snowflake::kTypeBits;
constexpr int kInstanceShift = Snowflake::kSequenceBits;
} // namespace

Snowflake::Snowflake(int app_type, int instance_id)
    : app_type_(app_type), instance_(instance_id)
{
    if (app_type < 1 || app_type > kMaxAppType)
        err_ = "snowflake: app_type 需在 1.." + std::to_string(kMaxAppType) + " 之间（收到 " +
               std::to_string(app_type) + "）";
    else if (instance_id < 1 || instance_id > kMaxInstance)
        err_ = "snowflake: instance 需在 1.." + std::to_string(kMaxInstance) + " 之间（收到 " +
               std::to_string(instance_id) + "）";
}

uint64_t Snowflake::Next()
{
    const uint64_t now_ms = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
    return NextAt(now_ms);
}

uint64_t Snowflake::NextAt(uint64_t now_ms)
{
    if (!err_.empty())
        return 0;
    if (now_ms < kEpochMs)
        now_ms = kEpochMs;

    // 无锁 CAS：状态打包为 [有效位 | 时间偏移(41) | 序列(10)]。
    // 同毫秒或时钟回拨时整体 +1（序列溢出自动进位到时间偏移，等价于顺延 1ms）；
    // 真实时间前进到更大毫秒时直接重置为新毫秒 + 序列 0。
    for (;;)
    {
        uint64_t old = state_.load(std::memory_order_relaxed);
        uint64_t desired;

        if (old == 0)
        {
            // 首次生成：时间取 max(now, epoch)，序列固定为 0。
            desired = kValidBit | ((now_ms - kEpochMs) << kSequenceBits);
        }
        else
        {
            const uint64_t old_offset = (old & ~kValidBit) >> kSequenceBits;
            const uint64_t old_ms     = kEpochMs + old_offset;
            if (now_ms > old_ms)
            {
                desired = kValidBit | ((now_ms - kEpochMs) << kSequenceBits);
            }
            else
            {
                // 同毫秒或时钟回拨：沿用逻辑时钟，只递增序列。
                desired = old + 1;
            }
        }

        const uint64_t offset = (desired & ~kValidBit) >> kSequenceBits;
        if (offset > kMaxTimeOffset)
            return 0; // 时间位耗尽（约 2095 年），调用方按生成失败处理

        if (state_.compare_exchange_weak(old, desired, std::memory_order_relaxed))
        {
            const uint64_t seq = desired & kSequenceMask;
            return (offset << kTimeShift) |
                   (static_cast<uint64_t>(app_type_) << kTypeShift) |
                   (static_cast<uint64_t>(instance_) << kInstanceShift) |
                   seq;
        }
    }
}

uint64_t Snowflake::Compose(uint64_t time_ms, int app_type, int instance_id, uint32_t sequence)
{
    if (app_type < 1 || app_type > kMaxAppType)
        return 0;
    if (instance_id < 1 || instance_id > kMaxInstance)
        return 0;
    if (sequence > kSequenceMask)
        return 0;
    if (time_ms < kEpochMs)
        return 0;
    const uint64_t offset = time_ms - kEpochMs;
    if (offset > kMaxTimeOffset)
        return 0;
    return (offset << kTimeShift) |
           (static_cast<uint64_t>(app_type) << kTypeShift) |
           (static_cast<uint64_t>(instance_id) << kInstanceShift) |
           static_cast<uint64_t>(sequence);
}

SnowflakeFields Snowflake::Decompose(uint64_t id)
{
    SnowflakeFields f;
    if (id == 0 || (id >> 63) != 0)
        return f;
    f.sequence = static_cast<uint32_t>(id & kSequenceMask);
    f.instance = static_cast<int>((id >> kInstanceShift) & kMaxInstance);
    f.app_type = static_cast<int>((id >> kTypeShift) & kMaxAppType);
    f.time_ms  = (id >> kTimeShift) + kEpochMs;
    return f;
}

} // namespace gb
