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
    std::lock_guard<std::mutex> lock(mutex_);
    return NextLocked(now_ms);
}

uint64_t Snowflake::NextLocked(uint64_t now_ms)
{
    if (!err_.empty())
        return 0;
    if (now_ms < kEpochMs)
        now_ms = kEpochMs;

    // 时钟回拨：沿用逻辑时钟 last_ms_（不倒退），只递增序列。
    uint64_t ts = has_last_ && now_ms < last_ms_ ? last_ms_ : now_ms;

    if (has_last_ && ts == last_ms_)
    {
        seq_ = (seq_ + 1) & kSequenceMask;
        if (seq_ == 0)
            ts = last_ms_ + 1; // 同毫秒 1024 个用尽 → 顺延 1ms
    }
    else
    {
        seq_ = 0;
    }

    const uint64_t offset = ts - kEpochMs;
    if (offset > kMaxTimeOffset)
        return 0; // 时间位耗尽（约 2095 年），调用方按生成失败处理

    last_ms_  = ts;
    has_last_ = true;
    return (offset << kTimeShift) |
           (static_cast<uint64_t>(app_type_) << kTypeShift) |
           (static_cast<uint64_t>(instance_) << kInstanceShift) |
           static_cast<uint64_t>(seq_);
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
