module;
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>
#include <cstdio>
#include <utility>

#include <asio.hpp>
#include <asio/error.hpp>
module gb.base.metrics;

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

/// FNV-1a：同一指标名恒定落在同一分片。
size_t HashName(std::string_view name)
{
    uint64_t h = 14695981039346656037ULL;
    for (const unsigned char c : name)
    {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return static_cast<size_t>(h);
}

} // namespace

Registry& Registry::Instance()
{
    // 进程级单例，故意不析构：中间件连接对象在静态析构阶段仍会写指标
    // （如 PgConnection/RedisConnection 析构时把 connected gauge 清零），
    // 若 Registry 先于它们销毁会触发 use-after-free（Linux 退出时 SIGSEGV）。
    static Registry* instance = new Registry();
    return *instance;
}

Registry::Shard& Registry::ShardFor(std::string_view name)
{
    return shards_[HashName(name) & (kShardCount - 1)];
}

const Registry::Shard& Registry::ShardFor(std::string_view name) const
{
    return shards_[HashName(name) & (kShardCount - 1)];
}

Registry::Family* Registry::AcquireFamily(std::map<std::string, Family>& families,
                                          const std::string& name, Kind kind)
{
    auto it = families.find(name);
    if (it == families.end())
    {
        Family f;
        f.kind = kind;
        it     = families.emplace(name, std::move(f)).first;
    }
    else if (it->second.kind != kind)
    {
        return nullptr;
    }
    return &it->second;
}

Registry::Cell* Registry::AcquirePlainCell(std::string_view name, Kind kind)
{
    const uint64_t h    = static_cast<uint64_t>(HashName(name));
    const size_t   base = static_cast<size_t>(h) & (kFastSlots - 1);

    // 热路径：按内容命中的缓存条目（无锁、无分配、无分片锁）
    for (size_t i = 0; i < kFastProbes; ++i)
    {
        const FastSlot&  slot = fast_[(base + i) & (kFastSlots - 1)];
        const FastEntry* e    = slot.entry.load(std::memory_order_acquire);
        if (!e)
            break;
        if (e->hash == h && e->name.size() == name.size() &&
            std::memcmp(e->name.data(), name.data(), name.size()) == 0)
        {
            return e->cell->kind == kind ? e->cell : nullptr;
        }
    }

    // 慢路径：分片锁内按名字查/建 Family 与 Cell，再回填缓存
    Shard& shard = ShardFor(name);
    std::lock_guard<std::mutex> lock(shard.mutex);
    Family* fam = AcquireFamily(shard.families, std::string(name), kind);
    if (!fam)
        return nullptr;
    if (!fam->plain)
    {
        auto cell  = std::make_unique<Cell>();
        cell->kind = kind;
        fam->plain = cell.get();
        shard.cells.push_back(std::move(cell));
    }
    Cell* cell = fam->plain;

    // 回填缓存：CAS 占空槽（并发插入同一指标时只有一个赢家，条目都留在 arena 里无害）
    for (size_t i = 0; i < kFastProbes; ++i)
    {
        FastSlot& slot = fast_[(base + i) & (kFastSlots - 1)];
        if (slot.entry.load(std::memory_order_acquire) != nullptr)
            continue;
        auto e = std::make_unique<FastEntry>();
        e->hash = h;
        e->cell = cell;
        e->name.assign(name);
        const FastEntry* raw = e.get();
        const FastEntry* expected = nullptr;
        if (slot.entry.compare_exchange_strong(expected, raw, std::memory_order_release,
                                               std::memory_order_relaxed))
        {
            shard.fast_entries.push_back(std::move(e));
            break;
        }
        // CAS 失败（别的写者刚占了槽）：继续找下一个空槽，原 entry 随 unique_ptr 析构
    }
    return cell;
}

bool Registry::ReadPlainValue(std::string_view name, Kind kind, double& out) const
{
    out = 0.0;
    const uint64_t h    = static_cast<uint64_t>(HashName(name));
    const size_t   base = static_cast<size_t>(h) & (kFastSlots - 1);
    for (size_t i = 0; i < kFastProbes; ++i)
    {
        const FastSlot&  slot = fast_[(base + i) & (kFastSlots - 1)];
        const FastEntry* e    = slot.entry.load(std::memory_order_acquire);
        if (!e)
            break;
        if (e->hash == h && e->name.size() == name.size() &&
            std::memcmp(e->name.data(), name.data(), name.size()) == 0)
        {
            if (e->cell->kind == kind)
                out = e->cell->value.load(std::memory_order_relaxed);
            return true;
        }
    }

    const Shard& shard = ShardFor(name);
    std::lock_guard<std::mutex> lock(shard.mutex);
    auto it = shard.families.find(std::string(name));
    if (it == shard.families.end() || it->second.kind != kind)
        return false;
    if (it->second.plain)
        out = it->second.plain->value.load(std::memory_order_relaxed);
    return true;
}

void Registry::Inc(std::string_view name, double delta)
{
    if (name.empty() || delta < 0.0)
        return;
    if (Cell* cell = AcquirePlainCell(name, Kind::Counter))
        cell->value.fetch_add(delta, std::memory_order_relaxed);
}

void Registry::Inc(std::string_view name, std::initializer_list<Label> labels, double delta)
{
    if (name.empty() || delta < 0.0)
        return;
    const std::string key = RenderLabels(labels);
    if (key.empty())
    {
        if (Cell* cell = AcquirePlainCell(name, Kind::Counter))
            cell->value.fetch_add(delta, std::memory_order_relaxed);
        return;
    }
    Shard&            shard = ShardFor(name);
    std::lock_guard<std::mutex> lock(shard.mutex);
    Family* fam = AcquireFamily(shard.families, std::string(name), Kind::Counter);
    if (!fam)
        return;
    fam->values[key] += delta;
}

void Registry::SetGauge(std::string_view name, double value)
{
    if (name.empty())
        return;
    if (Cell* cell = AcquirePlainCell(name, Kind::Gauge))
        cell->value.store(value, std::memory_order_relaxed);
}

void Registry::SetGauge(std::string_view name, std::initializer_list<Label> labels, double value)
{
    if (name.empty())
        return;
    const std::string key = RenderLabels(labels);
    if (key.empty())
    {
        if (Cell* cell = AcquirePlainCell(name, Kind::Gauge))
            cell->value.store(value, std::memory_order_relaxed);
        return;
    }
    Shard&            shard = ShardFor(name);
    std::lock_guard<std::mutex> lock(shard.mutex);
    Family* fam = AcquireFamily(shard.families, std::string(name), Kind::Gauge);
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
    Shard&            shard = ShardFor(name);
    std::lock_guard<std::mutex> lock(shard.mutex);
    Family* fam = AcquireFamily(shard.families, std::string(name), Kind::Histogram);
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
    Shard& shard = ShardFor(name);
    std::lock_guard<std::mutex> lock(shard.mutex);
    shard.helps[std::string(name)] = std::string(help);
}

double Registry::CounterValue(std::string_view name) const
{
    double v = 0.0;
    ReadPlainValue(name, Kind::Counter, v);
    return v;
}

double Registry::CounterValue(std::string_view name, std::initializer_list<Label> labels) const
{
    const std::string key = RenderLabels(labels);
    if (key.empty())
    {
        double v = 0.0;
        ReadPlainValue(name, Kind::Counter, v);
        return v;
    }
    const Shard&      shard = ShardFor(name);
    std::lock_guard<std::mutex> lock(shard.mutex);
    auto it = shard.families.find(std::string(name));
    if (it == shard.families.end() || it->second.kind != Kind::Counter)
        return 0.0;
    auto v = it->second.values.find(key);
    return v == it->second.values.end() ? 0.0 : v->second;
}

double Registry::GaugeValue(std::string_view name) const
{
    double v = 0.0;
    ReadPlainValue(name, Kind::Gauge, v);
    return v;
}

double Registry::GaugeValue(std::string_view name, std::initializer_list<Label> labels) const
{
    const std::string key = RenderLabels(labels);
    if (key.empty())
    {
        double v = 0.0;
        ReadPlainValue(name, Kind::Gauge, v);
        return v;
    }
    const Shard&      shard = ShardFor(name);
    std::lock_guard<std::mutex> lock(shard.mutex);
    auto it = shard.families.find(std::string(name));
    if (it == shard.families.end() || it->second.kind != Kind::Gauge)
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
    const Shard&      shard = ShardFor(name);
    std::lock_guard<std::mutex> lock(shard.mutex);
    auto it = shard.families.find(std::string(name));
    if (it == shard.families.end() || it->second.kind != Kind::Histogram)
        return 0.0;
    auto v = it->second.histograms.find(key);
    return v == it->second.histograms.end() ? 0.0 : static_cast<double>(v->second.count);
}

void Registry::Reset()
{
    // 先让热路径缓存失效，再清分片；旧 Cell 留在 arena 里（地址稳定），并发读不会 UAF
    for (auto& slot : fast_)
        slot.entry.store(nullptr, std::memory_order_release);
    for (auto& shard : shards_)
    {
        std::lock_guard<std::mutex> lock(shard.mutex);
        shard.families.clear();
    }
}

std::string Registry::Render() const
{
    // 逐分片取快照后立即释放锁，避免渲染期间阻塞全部分片的写入。
    std::vector<Snapshot> snapshot;
    for (const auto& shard : shards_)
    {
        std::lock_guard<std::mutex> lock(shard.mutex);
        for (const auto& [name, fam] : shard.families)
        {
            Snapshot s;
            s.name = name;
            s.fam  = fam;
            if (auto hit = shard.helps.find(name); hit != shard.helps.end())
            {
                s.has_help = true;
                s.help     = hit->second;
            }
            snapshot.push_back(std::move(s));
        }
    }
    // 旧版 families_ 是 std::map，按指标名排序输出；这里保持一致。
    std::sort(snapshot.begin(), snapshot.end(),
              [](const Snapshot& a, const Snapshot& b) { return a.name < b.name; });

    std::string out;
    for (const auto& s : snapshot)
    {
        const auto& name = s.name;
        const auto& fam  = s.fam;
        if (s.has_help)
        {
            out += "# HELP ";
            out += name;
            out += ' ';
            out += s.help;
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
            // 无标签值（原子 Cell）+ 带标签序列；旧格式里 key="" 排最前，这里保持同样顺序
            if (fam.plain)
            {
                out += name;
                out += ' ';
                AppendValue(out, fam.plain->value.load(std::memory_order_relaxed));
                out += '\n';
            }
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
