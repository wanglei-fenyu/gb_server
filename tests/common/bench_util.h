#pragma once
// ============================================================================
// tests/common/bench_util.h — 微基准计时与打印工具
//
// 不依赖 Catch2 benchmark 模块（避免额外链接配置），直接使用 steady_clock
// 统计 ns/op、ops/s、MB/s，并在 stdout 打印一行结果，便于对比回归。
// ============================================================================

#include <chrono>
#include <cstdio>
#include <cstdint>

namespace testutil
{

struct BenchStats
{
    double ns_per_op{0.0};
    double ops_per_sec{0.0};
    double mb_per_sec{0.0};
};

inline volatile uint64_t g_bench_sink = 0;

/// 运行基准：先 warmup 次预热，再执行 iters 次并统计。
/// bytes_per_op > 0 时额外打印吞吐 MB/s。
template <typename Fn>
BenchStats Measure(const char* name, int64_t bytes_per_op, int warmup, int iters, Fn&& fn)
{
    for (int i = 0; i < warmup; ++i)
        fn();

    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < iters; ++i)
        fn();
    const auto t1 = std::chrono::steady_clock::now();

    const double ns = static_cast<double>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());

    BenchStats s;
    s.ns_per_op   = ns / iters;
    s.ops_per_sec = static_cast<double>(iters) / (ns / 1e9);
    s.mb_per_sec  = bytes_per_op > 0
                        ? (static_cast<double>(bytes_per_op) * iters) / (ns / 1e9) / (1024.0 * 1024.0)
                        : 0.0;

    if (bytes_per_op > 0)
    {
        std::printf("  %-44s %10.1f ns/op %14.0f ops/s %9.1f MB/s\n",
                    name, s.ns_per_op, s.ops_per_sec, s.mb_per_sec);
    }
    else
    {
        std::printf("  %-44s %10.1f ns/op %14.0f ops/s\n",
                    name, s.ns_per_op, s.ops_per_sec);
    }
    std::fflush(stdout);
    return s;
}

inline void PrintBenchTitle(const char* title)
{
    std::printf("\n=== %s ===\n", title);
    std::fflush(stdout);
}

} // namespace testutil
