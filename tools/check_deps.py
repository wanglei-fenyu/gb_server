#!/usr/bin/env python3
"""gb_server 模块依赖方向检查（防劣化守卫）。

背景
----
所有可执行目标都通过 CMake 的 collectAllSrcFiles 全量 glob 引入 cpp_services/common/ 下每一个
源文件，因此"模块边界"在构建系统里并不存在，只能靠静态检查守住方向。

本脚本做三件事：
  1. 统计 cpp_services/common/ 内项目内 #include "..." 的跨模块边；
  2. 检查禁止边（已修掉的反向依赖）是否复现；
  3. 检查头文件级双向 include 对（直接形成环）是否新增。

分层约定（数字越小越底层，低层不得引用高层）：
  L0 基础/横切：define / misc / log / buffer / timer / ctrl / observability / security
  L1 能力层：network / worker / script / middleware
  L2 编排层：app

observability / security 属于横切关注点（各层都会埋点/取哈希），按"高层"划分
会产生大量无意义误报，因此归入 L0；真正的方向约束是"app 只能被最外层依赖"。

用法：
  python tools/check_deps.py                # 报告（退出码 0）
  python tools/check_deps.py --strict       # 出现违规时退出码 1（可放 CI / pre-commit）
  python tools/check_deps.py --upward       # 额外列出当前所有"低层引用高层"的边
"""

from __future__ import annotations

import argparse
import re
import sys
from collections import defaultdict
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SRC = ROOT / "cpp_services" / "common"

LAYER = {
    0: {"define", "misc", "log", "buffer", "timer", "ctrl",
        "observability", "security"},
    1: {"network", "worker", "script", "middleware"},
    2: {"app"},
}
MODULE_LAYER = {m: lvl for lvl, mods in LAYER.items() for m in mods}
HEADER_EXT = {".h", ".hpp"}

# 已切断的反向依赖：文件 -> 被禁止 include 的项目内路径。
# 每条都要写清原因，避免后人凭"顺手"重新加回来。
FORBIDDEN_EDGES = {
    ("network/manager/network_manager.cpp", "app/types.h"):
        "网络层不得读取 AppTypeMgr 配置；IP/端口由 ServerApp 在启动时注入",
    ("observability/admin_config.h", "app/types.h"):
        "admin 配置接口用 int 传 APP_TYPE 数值，types.h 只在 .cpp 内包含",
}

# 现存、经评估后保留的"低层引用高层"例外。
# 前提：被引用方不得反向引用回来，且引用只在头文件/实现的最小范围内。
ALLOWED_EXCEPTIONS = {
    ("define/define.h", "log/net_log_help.h"):
        "同层：NETWORK_LOG 宏需要 NET_LOG_INFO；net_log_help.h 纯标准库，不反向依赖 define",
    ("log/log.h", "observability/trace.h"):
        "同层：日志前缀需要 trace::Current()；trace.h 纯标准库，不反向依赖 log",
    ("misc/process_io_context.cpp", "network/io/io_service_pool.h"):
        "进程级 io_context 由网络层 IO 池提供；后续应下沉到 L0 的独立 io 池类型",
    ("timer/register_timer.cpp", "script/script.h"):
        "Lua 定时器绑定属胶水代码；注册实现放在 timer 目录是历史布局",
    ("timer/register_timer.cpp", "worker/worker.h"):
        "同上：需要取 worker 的 Lua generation 作为 timer owner",
    ("timer/register_timer.cpp", "worker/worker_manager.h"):
        "同上：注册入口需要枚举 worker",
    ("observability/admin_config.cpp", "app/types.h"):
        "实现层需要 AppTypeMgr 解析服务名；对外接口已用 int 隔离，头文件不含此依赖",
    ("observability/admin_server.cpp", "network/http/json_response.h"):
        "admin 管理面是 HTTP 应用，逻辑上属 L1/L2；文件置于 observability 属历史目录布局",
    ("observability/admin_server.cpp", "network/http/server_http.hpp"):
        "同上：复用通用 HTTP 服务器实现，仅监听 127.0.0.1",
    ("observability/admin_server.cpp", "script/lua_reload.h"):
        "同上：/admin/lua/* 路由需要调用 LuaReloadManager",
}

# 现存头文件级双向 include 对：当前为 0 对，新增任何一对都视为环化风险。
ALLOWED_HEADER_CYCLES: set = set()

INCLUDE_RE = re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]', re.MULTILINE)


def rel(path: Path) -> str:
    return path.relative_to(SRC).as_posix()


def module_of(rel_path: str) -> str | None:
    top = rel_path.split("/", 1)[0]
    return top if top in MODULE_LAYER else None


def scan():
    """返回 (edges, forbidden_hits, exception_hits, header_cycles)。"""
    edges: list[tuple[str, str, int]] = []          # (源文件, 目标, 行号)
    forbidden_hits: list[str] = []
    exception_hits: list[str] = []

    for path in sorted(SRC.rglob("*")):
        if path.suffix not in {".h", ".hpp", ".cpp", ".cc"}:
            continue
        text = path.read_text(encoding="utf-8", errors="replace")
        src_rel = rel(path)
        for m in INCLUDE_RE.finditer(text):
            target = m.group(1)
            if not target.startswith(("app/", "define/", "misc/", "log/", "buffer/",
                                     "timer/", "ctrl/", "network/", "worker/",
                                     "script/", "middleware/", "observability/",
                                     "security/")):
                continue
            line = text.count("\n", 0, m.start()) + 1
            edges.append((src_rel, target, line))
            key = (src_rel, target)
            if key in FORBIDDEN_EDGES:
                forbidden_hits.append(f"{src_rel}:{line} -> {target}  ({FORBIDDEN_EDGES[key]})")
            if key in ALLOWED_EXCEPTIONS:
                exception_hits.append(f"{src_rel}:{line} -> {target}  ({ALLOWED_EXCEPTIONS[key]})")

    # 头文件级双向 include：A 引 B 且 B 引 A（按模块内相对路径无法直接判定，
    # 因此用"目标路径 ⊆ cpp_services/common/ 且源文件也是头文件"来配对）
    header_edges = {(s, t) for s, t, _ in edges
                    if Path(s).suffix in HEADER_EXT and Path(t).suffix in HEADER_EXT}
    cycles = set()
    for a, b in header_edges:
        if (b, a) in header_edges:
            cycles.add(frozenset({a, b}))
    new_cycles = sorted(cycles - ALLOWED_HEADER_CYCLES, key=lambda s: sorted(s))
    return edges, forbidden_hits, exception_hits, new_cycles, cycles


def upward_edges(edges):
    out = []
    for s, t, line in edges:
        sm, tm = module_of(s), module_of(t)
        if sm is None or tm is None or sm == tm:
            continue
        if MODULE_LAYER[tm] > MODULE_LAYER[sm]:
            out.append((s, t, line, MODULE_LAYER[sm], MODULE_LAYER[tm]))
    return sorted(out)


def main() -> int:
    ap = argparse.ArgumentParser(description="gb_server 模块依赖方向检查")
    ap.add_argument("--strict", action="store_true", help="出现违规时返回退出码 1")
    ap.add_argument("--upward", action="store_true", help="列出所有低层引用高层的边")
    args = ap.parse_args()

    edges, forbidden, exceptions, new_cycles, all_cycles = scan()
    cross = [(s, t, l) for s, t, l in edges
             if module_of(s) and module_of(t) and module_of(s) != module_of(t)]

    print(f"扫描 cpp_services/common/：{len(list(SRC.rglob('*.cpp'))) + len(list(SRC.rglob('*.h')))}+ 文件，"
          f"{len(edges)} 条项目内 include，{len(cross)} 条跨模块边")
    print("分层：L0=" + ",".join(sorted(LAYER[0])) + " | L1=" +
          ",".join(sorted(LAYER[1])) + " | L2=" + ",".join(sorted(LAYER[2])))

    print(f"\n[禁止边] {len(forbidden)} 条（应为 0）")
    for line in forbidden:
        print("  VIOLATION " + line)

    print(f"\n[头文件双向 include] 已知 {len(all_cycles)} 对，新增 {len(new_cycles)} 对（应为 0）")
    for pair in new_cycles:
        print("  VIOLATION " + " <-> ".join(sorted(pair)))

    print(f"\n[已登记例外] {len(exceptions)} 条")
    for line in exceptions:
        print("  OK " + line)

    up = upward_edges(edges)
    unregistered = [(s, t, line, sl, tl) for s, t, line, sl, tl in up
                    if (s, t) not in ALLOWED_EXCEPTIONS]
    print(f"\n[低层引用高层] 共 {len(up)} 条，未登记 {len(unregistered)} 条（应为 0）")
    if args.upward:
        for s, t, line, sl, tl in up:
            mark = "OK" if (s, t) in ALLOWED_EXCEPTIONS else "--"
            print(f"  {mark} L{sl}->L{tl} {s}:{line} -> {t}")
    for s, t, line, sl, tl in unregistered:
        print(f"  VIOLATION L{sl}->L{tl} {s}:{line} -> {t}")

    violations = len(forbidden) + len(new_cycles) + len(unregistered)
    print(f"\n结论：{'有违规' if violations else '无违规'}（violations={violations}）")
    return 1 if (args.strict and violations) else 0


if __name__ == "__main__":
    sys.exit(main())
