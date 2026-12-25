#pragma once
// 轻量进程内指标注册表（无第三方依赖）：
//   - Counter：单调递增（请求数、错误数等）
//   - Gauge  ：当前值（连接数、队列长度等）
//   - Histogram：固定桶直方图（RPC 时延等，单位秒）
// 支持可选的 key="value" 标签与 # HELP 说明文本；线程安全；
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
#include <array>
#include <cstdint>
#include <initializer_list>
#include <map>
#include <mutex>
#include <string>
#include <string_view>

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
    Registry() = default;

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

    struct Family
    {
        Kind                                 kind = Kind::Counter;
        std::map<std::string, double>        values;
        std::map<std::string, HistogramState> histograms;
    };

    /// 取指标族；不存在则按 kind 创建；同名类型冲突返回 nullptr。
    Family* AcquireFamily(const std::string& name, Kind kind);

    mutable std::mutex                 mutex_;
    std::map<std::string, Family>      families_;
    std::map<std::string, std::string> helps_;
};

} // namespace gb::metrics
