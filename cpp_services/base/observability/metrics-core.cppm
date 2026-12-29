// ============================================================================
// gb.base.metrics : core — Label、Registry 与无锁快路径实现
// ============================================================================
module;
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

export module gb.base.metrics : core;
export {
// 轻量进程内指标注册表（无第三方依赖）：
//   - Counter：单调递增（请求数、错误数等）
//   - Gauge  ：当前值（连接数、队列长度等）
//   - Histogram：固定桶直方图（RPC 时延等，单位秒）
// 支持可选的 key="value" 标签与 # HELP 说明文本；线程安全；
// 按指标名分片加锁，高频埋点不会全表争一把锁；
// 导出 Prometheus 文本格式（text/plain; version=0.0.4）。
//
// 用法：
//   Registry::Instance().Inc("gb_connections_total");
//   Registry::Instance().SetGauge("gb_worker_queue_depth", {{"worker", "0"}}, 12);
//   Registry::Instance().Observe("gb_rpc_duration_seconds", 0.012);
//   Registry::Instance().SetHelp("gb_connections_total", "Total accepted TCP connections.");
//
// 指标名约定：snake_case，Counter 以 _total 结尾；进程级内置指标
// （uptime/build_info）由 AdminServer 的 /metrics 端点统一追加。
//
// 同一指标名只能属于一种类型（counter/gauge/histogram）；类型冲突的写入会被忽略。

namespace gb::metrics
{

/// 指标标签（key=value）。值中的 \、\"、换行在渲染时会转义。
struct Label
{
    std::string_view key;
    std::string_view value;
};

class Registry
{
public:
    static Registry& Instance();

    /// 默认构造独立注册表（单测注入用）；生产代码请使用 Instance() 单例。
    Registry() = default;

    // ── 写入 ────────────────────────────────────────────────────────────

    /// Counter 增加 delta（默认 1；delta 为负时忽略）。
    void Inc(std::string_view name, double delta = 1.0);
    void Inc(std::string_view name, std::initializer_list<Label> labels, double delta = 1.0);

    /// Gauge 设为指定值。
    void SetGauge(std::string_view name, double value);
    void SetGauge(std::string_view name, std::initializer_list<Label> labels, double value);

    /// 直方图观测（单位：秒）；桶边界见 metrics.cpp。
    void Observe(std::string_view name, double seconds);
    void Observe(std::string_view name, std::initializer_list<Label> labels, double seconds);

    /// 指标说明（# HELP 文本）；可在任意时刻调用，Render 时按指标名输出一次。
    void SetHelp(std::string_view name, std::string_view help);

    // ── 读取（测试/调试）───────────────────────────────────────────────

    double CounterValue(std::string_view name) const;
    double GaugeValue(std::string_view name) const;
    double CounterValue(std::string_view name, std::initializer_list<Label> labels) const;
    double GaugeValue(std::string_view name, std::initializer_list<Label> labels) const;
    double HistogramCount(std::string_view name) const;
    double HistogramCount(std::string_view name, std::initializer_list<Label> labels) const;

    /// 渲染 Prometheus 文本（每行以 \n 结尾；无指标时返回空串）。
    std::string Render() const;

    /// 清空全部观测数据（保留 HELP 文本），主要用于单元测试隔离。
    void Reset();

private:
    enum class Kind
    {
        Counter,
        Gauge,
        Histogram,
    };
    static constexpr size_t kHistogramBucketCount = 12;

    struct HistogramState
    {
        std::array<uint64_t, kHistogramBucketCount + 1> buckets{};
        double                                          sum   = 0.0;
        uint64_t                                        count = 0;
    };

    /// 无标签 Counter/Gauge 的原子存储单元：热路径直接 fetch_add / store，
    /// 不取分片锁、不构造 key 字符串。单元由 Shard::cells 拥有，地址稳定到 Registry 析构；
    /// Reset 后旧单元留作孤儿（值不再可达），保证并发读不会 UAF。
    struct Cell
    {
        Kind                kind = Kind::Counter;
        std::atomic<double> value{0.0};
    };

    struct Family
    {
        Kind                                  kind  = Kind::Counter;
        Cell*                                 plain = nullptr; // 无标签值（Cell 由 Shard::cells 拥有）
        std::map<std::string, double>         values;          // 带标签序列（key 非空）
        std::map<std::string, HistogramState> histograms;
    };

    /// 无标签热路径的按名缓存条目（内容匹配：hash + len + memcmp，不依赖字符串地址稳定）
    struct FastEntry
    {
        uint64_t    hash = 0;
        Cell*       cell = nullptr;
        std::string name;
    };
    struct FastSlot
    {
        std::atomic<const FastEntry*> entry{nullptr};
    };
    static constexpr size_t kFastSlots  = 1024; // 2 的幂
    static constexpr size_t kFastProbes = 6;

    /// 一个分片：独立锁 + 自己的指标族与 HELP，按指标名哈希归属。
    struct Shard
    {
        mutable std::mutex                         mutex;
        std::map<std::string, Family>              families;
        std::map<std::string, std::string>         helps;
        std::deque<std::unique_ptr<Cell>>          cells;        // 无标签 Cell arena（生命周期 = Registry）
        std::deque<std::unique_ptr<FastEntry>>     fast_entries; // 热路径缓存条目 arena
    };

    /// Render 用的快照：在分片锁内拷贝出来，渲染阶段不持锁。
    struct Snapshot
    {
        std::string name;
        Family      fam;
        std::string help;
        bool        has_help = false;
    };

    static constexpr size_t kShardCount = 16; // 必须为 2 的幂

    Shard&       ShardFor(std::string_view name);
    const Shard& ShardFor(std::string_view name) const;

    /// 取指标族；不存在则按 kind 创建；同名类型冲突返回 nullptr。
    static Family* AcquireFamily(std::map<std::string, Family>& families,
                                 const std::string& name, Kind kind);

    /// 无标签写入热路径：查/建 Cell（命中缓存时零锁零分配）；类型冲突返回 nullptr。
    Cell* AcquirePlainCell(std::string_view name, Kind kind);

    /// 无标签读取路径：未找到或类型不符时 out = 0 并返回 false。
    bool ReadPlainValue(std::string_view name, Kind kind, double& out) const;

    std::array<Shard, kShardCount> shards_;
    std::array<FastSlot, kFastSlots> fast_;
};

} // namespace gb::metrics
} // export
