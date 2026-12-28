#pragma once
// ============================================================================
// common/misc/snowflake.h — 雪花 ID 生成器（C++ / Go 共用的位域契约）
//
// 64 位布局（高位 → 低位）：
//   1 位  符号位      恒 0（ID 为正有符号整数，JSON / JS / PG BIGINT 友好）
//  41 位  毫秒时间戳  相对 kEpochMs 的偏移（约 69.7 年，到 2095 年）
//   5 位  服务类型    APP_TYPE（1..31，当前 1..7：db/game/scene/gateway/login/mail/chat）
//   7 位  实例号      进程实例号（1..127；config.yml 实例上限 kMaxInstanceId=100）
//  10 位  序列号      同一毫秒同一节点 0..1023，溢出顺延到下一毫秒
//
// 每个进程只建一个生成器（同实例号的多个 Worker/线程共享，构造后并发安全）：
// 服务类型取 APP_TYPE，实例号取 InstanceId()；不同服务类型/实例天然不冲突，
// db 注册玩家、game 生成房间/实体等都用同一套规则，不额外维护"服务类型"枚举。
//
// 时钟回拨：用逻辑时钟兜底——时间不倒退，继续在 last_ms 上递增序列，
// 序列溢出则推进 1ms，保证生成结果严格单调递增且不重复。
// ============================================================================
#include <cstdint>
#include <mutex>
#include <string>

namespace gb
{

/// 解包后的雪花 ID 字段（time_ms 为绝对 Unix 毫秒）。
struct SnowflakeFields
{
    uint64_t time_ms{0};
    int      app_type{0};
    int      instance{0};
    uint32_t sequence{0};
};

class Snowflake
{
public:
    /// 自定义纪元：2026-01-01 00:00:00 UTC（41 位毫秒约可用到 2095 年）。
    static constexpr uint64_t kEpochMs       = 1767225600000ULL;
    static constexpr int      kTimeBits      = 41;
    static constexpr int      kTypeBits      = 5;
    static constexpr int      kInstanceBits  = 7;
    static constexpr int      kSequenceBits  = 10;
    static constexpr int      kMaxAppType    = (1 << kTypeBits) - 1;      // 31
    static constexpr int      kMaxInstance   = (1 << kInstanceBits) - 1;  // 127
    static constexpr uint32_t kSequenceMask  = (1u << kSequenceBits) - 1; // 1023
    static constexpr uint64_t kMaxTimeOffset = (1ULL << kTimeBits) - 1;

    /// app_type 1..31、instance_id 1..127；越界时构造对象无效（Valid()==false），Next() 返回 0。
    Snowflake(int app_type, int instance_id);

    bool Valid() const { return err_.empty(); }
    const std::string& Error() const { return err_; }
    int  AppType() const { return app_type_; }
    int  InstanceId() const { return instance_; }

    /// 取系统当前时间生成下一个 ID；对象无效或时间位耗尽时返回 0。
    uint64_t Next();
    /// 测试/回放用：以指定"当前 Unix 毫秒"推进生成器；其余语义同 Next()。
    uint64_t NextAt(uint64_t now_ms);

    /// 按位域拼装 ID（time_ms 为绝对 Unix 毫秒）；字段越界或时间不在 41 位范围内返回 0。
    static uint64_t Compose(uint64_t time_ms, int app_type, int instance_id, uint32_t sequence);
    /// 解包 ID（0 或高位有符号位为 1 时返回全 0 字段，可用 time_ms==0 判非法）。
    static SnowflakeFields Decompose(uint64_t id);

private:
    uint64_t NextLocked(uint64_t now_ms);

    int         app_type_{0};
    int         instance_{0};
    std::string err_;
    std::mutex  mutex_;
    bool        has_last_{false};
    uint64_t    last_ms_{0};
    uint32_t    seq_{0};
};

} // namespace gb
