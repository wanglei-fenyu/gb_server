#include "observability/metrics.h"

#include <cstdio>
#include <utility>

namespace gb::metrics
{

namespace
{

/// 直方图桶上界（秒）：1ms 到 10s，超出进入 +Inf。
constexpr double kHistogramBounds[12] = {
    0.001, 0.005, 0.01, 0.025, 0.05, 0.1, 0.25, 0.5, 1.0, 2.5, 5.0, 10.0};

/// 与 kHistogramBounds 对应的 le 文本（避免 %.6g 输出 10 变 "10" 等其他格式差异）。
constexpr const char* kHistogramBoundText[12] = {
    "0.001", "0.005", "0.01", "0.025", "0.05", "0.1", "0.25", "0.5", "1", "2.5", "5", "10"};

constexpr size_t kBucketCount = 12;

void AppendEscapedLabelValue(std::string& out, std::string_view value)
{
    for (char c : value)
    {
        switch (c)
        {
            case '\\':
                out += "\\\\";
                break;
            case '"':
                out += "\\\"";
                break;
            case '\n':
                out += "\\n";
                break;
            default:
                out += c;
                break;
        }
    }
}

/// 渲染标签串：key="value",key2="value2"；忽略空 key。
std::string RenderLabels(std::initializer_list<Label> labels)
{
    std::string out;
    bool        first = true;
    for (const auto& l : labels)
    {
        if (l.key.empty())
            continue;
        if (!first)
            out += ',';
        first = false;
        out += l.key;
        out += "=\"";
        AppendEscapedLabelValue(out, l.value);
        out += '"';
    }
    return out;
}

void AppendValue(std::string& out, double value)
{
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.6g", value);
    out += buf;
}

void AppendCount(std::string& out, uint64_t value)
{
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%llu", static_cast<unsigned long long>(value));
    out += buf;
}

const char* KindName(int kind)
{
    switch (kind)
    {
        case 0:
            return "counter";
        case 1:
            return "gauge";
        default:
            return "histogram";
    }
}

} // namespace

Registry& Registry::Instance()
{
    static Registry instance;
    return instance;
}

Registry::Family* Registry::AcquireFamily(const std::string& name, Kind kind)
{
    auto it = families_.find(name);
    if (it == families_.end())
    {
        Family f;
        f.kind = kind;
        it     = families_.emplace(name, std::move(f)).first;
    }
    else if (it->second.kind != kind)
    {
        return nullptr;
    }
    return &it->second;
}

void Registry::Inc(std::string_view name, double delta)
{
    Inc(name, {}, delta);
}

void Registry::Inc(std::string_view name, std::initializer_list<Label> labels, double delta)
{
    if (name.empty() || delta < 0.0)
        return;
    const std::string key = RenderLabels(labels);
    std::lock_guard<std::mutex> lock(mutex_);
    Family* fam = AcquireFamily(std::string(name), Kind::Counter);
    if (!fam)
        return;
    fam->values[key] += delta;
}

void Registry::SetGauge(std::string_view name, double value)
{
    SetGauge(name, {}, value);
}

void Registry::SetGauge(std::string_view name, std::initializer_list<Label> labels, double value)
{
    if (name.empty())
        return;
    const std::string key = RenderLabels(labels);
    std::lock_guard<std::mutex> lock(mutex_);
    Family* fam = AcquireFamily(std::string(name), Kind::Gauge);
    if (!fam)
        return;
    fam->values[key] = value;
}

void Registry::Observe(std::string_view name, double seconds)
{
    Observe(name, {}, seconds);
}

void Registry::Observe(std::string_view name, std::initializer_list<Label> labels, double seconds)
{
    if (name.empty() || !(seconds >= 0.0))
        return;
    const std::string key = RenderLabels(labels);
    std::lock_guard<std::mutex> lock(mutex_);
    Family* fam = AcquireFamily(std::string(name), Kind::Histogram);
    if (!fam)
        return;
    auto& h = fam->histograms[key];
    size_t idx = kBucketCount;
    for (size_t i = 0; i < kBucketCount; ++i)
    {
        if (seconds <= kHistogramBounds[i])
        {
            idx = i;
            break;
        }
    }
    ++h.buckets[idx];
    ++h.count;
    h.sum += seconds;
}

void Registry::SetHelp(std::string_view name, std::string_view help)
{
    if (name.empty())
        return;
    std::lock_guard<std::mutex> lock(mutex_);
    helps_[std::string(name)] = std::string(help);
}

double Registry::CounterValue(std::string_view name) const
{
    return CounterValue(name, {});
}

double Registry::CounterValue(std::string_view name, std::initializer_list<Label> labels) const
{
    const std::string key = RenderLabels(labels);
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = families_.find(std::string(name));
    if (it == families_.end() || it->second.kind != Kind::Counter)
        return 0.0;
    auto v = it->second.values.find(key);
    return v == it->second.values.end() ? 0.0 : v->second;
}

double Registry::GaugeValue(std::string_view name) const
{
    return GaugeValue(name, {});
}

double Registry::GaugeValue(std::string_view name, std::initializer_list<Label> labels) const
{
    const std::string key = RenderLabels(labels);
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = families_.find(std::string(name));
    if (it == families_.end() || it->second.kind != Kind::Gauge)
        return 0.0;
    auto v = it->second.values.find(key);
    return v == it->second.values.end() ? 0.0 : v->second;
}

double Registry::HistogramCount(std::string_view name) const
{
    return HistogramCount(name, {});
}

double Registry::HistogramCount(std::string_view name, std::initializer_list<Label> labels) const
{
    const std::string key = RenderLabels(labels);
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = families_.find(std::string(name));
    if (it == families_.end() || it->second.kind != Kind::Histogram)
        return 0.0;
    auto v = it->second.histograms.find(key);
    return v == it->second.histograms.end() ? 0.0 : static_cast<double>(v->second.count);
}

void Registry::Reset()
{
    std::lock_guard<std::mutex> lock(mutex_);
    families_.clear();
}

std::string Registry::Render() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    std::string out;
    for (const auto& [name, fam] : families_)
    {
        if (auto hit = helps_.find(name); hit != helps_.end())
        {
            out += "# HELP ";
            out += name;
            out += ' ';
            out += hit->second;
            out += '\n';
        }
        out += "# TYPE ";
        out += name;
        out += ' ';
        out += KindName(static_cast<int>(fam.kind));
        out += '\n';

        if (fam.kind == Kind::Histogram)
        {
            for (const auto& [key, h] : fam.histograms)
            {
                uint64_t cumulative = 0;
                for (size_t i = 0; i <= kBucketCount; ++i)
                {
                    cumulative += h.buckets[i];
                    out += name;
                    out += "_bucket{";
                    if (!key.empty())
                    {
                        out += key;
                        out += ',';
                    }
                    out += "le=\"";
                    out += (i < kBucketCount ? kHistogramBoundText[i] : "+Inf");
                    out += "\"} ";
                    AppendCount(out, cumulative);
                    out += '\n';
                }
                out += name;
                out += "_sum";
                if (!key.empty())
                {
                    out += '{';
                    out += key;
                    out += '}';
                }
                out += ' ';
                AppendValue(out, h.sum);
                out += '\n';

                out += name;
                out += "_count";
                if (!key.empty())
                {
                    out += '{';
                    out += key;
                    out += '}';
                }
                out += ' ';
                AppendCount(out, h.count);
                out += '\n';
            }
        }
        else
        {
            for (const auto& [key, value] : fam.values)
            {
                out += name;
                if (!key.empty())
                {
                    out += '{';
                    out += key;
                    out += '}';
                }
                out += ' ';
                AppendValue(out, value);
                out += '\n';
            }
        }
    }
    return out;
}

} // namespace gb::metrics
