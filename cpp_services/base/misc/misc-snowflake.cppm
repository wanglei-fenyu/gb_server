// ============================================================================
// gb.base.misc : snowflake — 雪花 ID 生成器（C++ / Go 共用的位域契约）
//   实现单元：snowflake.cpp（module gb.base.misc;）
// ============================================================================
module;
#include <atomic>
#include <cstdint>
#include <string>

export module gb.base.misc : snowflake;
export {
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
    /// 单个原子状态：bit63 有效位，低 10 位序列，其余 41 位为相对纪元的毫秒偏移。
    /// 同毫秒递增与序列溢出进位直接通过 +1 完成，无需锁住多个字段。
    static constexpr uint64_t kValidBit = 1ULL << 63;

    int                app_type_{0};
    int                instance_{0};
    std::string        err_;
    std::atomic<uint64_t> state_{0};
};

} // namespace gb
} // export
