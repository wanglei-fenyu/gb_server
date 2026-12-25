#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
gb_server tests 一键运行脚本

用法:
    python tests/scripts/run_tests.py unit
    python tests/scripts/run_tests.py unit microbench
    python tests/scripts/run_tests.py all
    python tests/scripts/run_tests.py all --bin build/Debug/Debug/bin/gb_tests.exe
    python tests/scripts/run_tests.py unit --extra -s           # 透传 Catch2 参数

说明:
    - 默认自动查找 build/{Debug,Release}/.../bin/gb_tests(.exe)
    - 每个 suite 单独调用一次 gb_tests，便于区分退出码与输出
"""
import argparse
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SUITES = {
    "unit": "[unit]",
    "microbench": "[microbench]",
    "macrobench": "[macrobench]",
    "lua-unit": "[lua-unit]",
    "lua-integration": "[lua-integration]",
}
ALL_SUITES = list(SUITES.keys())

CANDIDATES = [
    ROOT / "build/Debug/Debug/bin/gb_tests.exe",
    ROOT / "build/Debug/Debug/bin/gb_tests",
    ROOT / "build/Release/Release/bin/gb_tests.exe",
    ROOT / "build/Release/Release/bin/gb_tests",
]


def find_binary(explicit: str | None) -> Path:
    if explicit:
        p = Path(explicit)
        if not p.is_absolute():
            p = ROOT / p
        if p.is_file():
            return p
        sys.exit(f"[run_tests] 找不到可执行文件: {explicit}")

    for candidate in CANDIDATES:
        if candidate.is_file():
            return candidate

    sys.exit(
        "[run_tests] 找不到 gb_tests，请先构建:\n"
        "  cmake --preset conan-debug && cmake --build --preset conan-debug --target gb_tests"
    )


def main() -> int:
    parser = argparse.ArgumentParser(description="运行 gb_server tests/ 下的测试与基准")
    parser.add_argument(
        "suites",
        nargs="*",
        default=["all"],
        help="要运行的套件: all | unit | microbench | macrobench | lua-unit | lua-integration（可多个）",
    )
    parser.add_argument("--bin", default=None, help="gb_tests 可执行文件路径")
    parser.add_argument(
        "--extra",
        nargs=argparse.REMAINDER,
        default=[],
        help="透传给 gb_tests 的额外参数，例如 --extra -s",
    )
    args = parser.parse_args()

    binary = find_binary(args.bin)

    suites: list[str] = []
    for s in args.suites:
        if s == "all":
            suites.extend(ALL_SUITES)
        elif s in SUITES:
            suites.append(s)
        else:
            sys.exit(f"[run_tests] 未知套件: {s}（可选: all/{'/'.join(ALL_SUITES)}）")

    # 去重保序
    seen = set()
    ordered = [s for s in suites if not (s in seen or seen.add(s))]

    failures: list[str] = []
    for suite in ordered:
        tag = SUITES[suite]
        cmd = [str(binary), tag] + [e for e in args.extra if e != "--"]
        print(f"\n{'=' * 70}")
        print(f"[run_tests] suite={suite} tag={tag}")
        print(f"[run_tests] {' '.join(cmd)}")
        print(f"{'=' * 70}", flush=True)

        rc = subprocess.call(cmd, cwd=str(binary.parent))
        if rc != 0:
            failures.append(suite)
            print(f"[run_tests] suite={suite} FAILED (exit={rc})", flush=True)
        else:
            print(f"[run_tests] suite={suite} PASSED", flush=True)

    print(f"\n{'=' * 70}")
    if failures:
        print(f"[run_tests] 失败套件: {', '.join(failures)}")
        return 1
    print(f"[run_tests] 全部套件通过: {', '.join(ordered)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
