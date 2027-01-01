#!/usr/bin/env python3
"""gb_server 分层依赖检查（防劣化守卫）。

物理目录即依赖层次（低层不得依赖高层，层内在各自目录内按主题分组）：

  L0 base/        基础层   gb.base.*        （define/log/misc/buffer/timer/ctrl/security/observability/msgpack）
  L1 contracts/   契约     gb.contracts     （被上层引用，不引用任何第一方模块）
  L2 component/   中层组件（按子目录分组；模块前缀保持不变，避免 import 大规模改名）
       net/       gb.net.*
       script/    gb.script.*
       middleware/ gb.middleware.*
  L3 runtime/     中上层   gb.runtime.*     （worker/router/rpc/network/http/admin/app）
  L4 assembly/    高层     gb.assembly.*    （注册胶水 / Lua 绑定 / 中间件装配）
  L5 server/      业务层   gb.server.<svc>.{core,app}（每个服务收敛在 server/<svc>/：
                          main.cpp + CMakeLists.txt 在服务根，core/ 与 app/ 是模块目录，
                          模块根只放主接口 <svc>_<kind>.cppm，分片各自放进 <分片>/ 子目录）
  （protobuf/ 为生成代码，不参与检查）

本脚本检查三件事：
  1. 落层：每个 .cppm/.cpp 声明的模块前缀必须与所在目录层一致
     （例如 base/ 下只能出现 gb.base.*，runtime/ 下只能出现 gb.runtime.*）；
  2. 方向：import/export import 的目标层不得高于源文件所在层
     （例如 base/ 不得 import gb.runtime.* / gb.assembly.*）；
  3. CMake 链接方向：target_link_libraries 不得由低层指向高层，且服务 core 库
     不得链接 L4 装配库 gb_assembly（import 扫描看不到 GMF #include 与链接传递，
     这条用于补上 CMake 链接图的盲区）。

用法：
  python tools/check_deps.py                # 报告（退出码 0）
  python tools/check_deps.py --strict       # 出现违规时退出码 1（可放 CI / pre-commit）
"""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SRC = ROOT / "cpp_services"

# 顶层目录 -> (层号, 模块前缀)；component/ 的前缀由 COMPONENT_LAYERS 细分
DIR_LAYERS: dict[str, tuple[int, str | None]] = {
    "base": (0, "gb.base"),
    "contracts": (1, "gb.contracts"),
    "component": (2, None),
    "runtime": (3, "gb.runtime"),
    "assembly": (4, "gb.assembly"),
    "server": (5, "gb.server"),
}

# component/<子目录> -> (层号, 模块前缀)
COMPONENT_LAYERS: dict[str, tuple[int, str]] = {
    "net": (2, "gb.net"),
    "script": (2, "gb.script"),
    "middleware": (2, "gb.middleware"),
}

# 模块前缀 -> 层号（含 server.<svc> 通配）
MODULE_LAYERS: list[tuple[str, int]] = [
    ("gb.base", 0),
    ("gb.contracts", 1),
    ("gb.net", 2),
    ("gb.script", 2),
    ("gb.middleware", 2),
    ("gb.runtime", 3),
    ("gb.assembly", 4),
    ("gb.server", 5),
]

MODULE_RE = re.compile(
    r"^[ \t]*(?:export[ \t]+)?module[ \t]+([A-Za-z_][A-Za-z0-9_.]*)"
    r"(?:[ \t]*:[ \t]*[A-Za-z_][A-Za-z0-9_]*)?[ \t]*;", re.M)
IMPORT_RE = re.compile(
    r"^[ \t]*(?:export[ \t]+|private[ \t]+)?import[ \t]+([A-Za-z_][A-Za-z0-9_.]*)"
    r"([ \t]*:[ \t]*[A-Za-z_][A-Za-z0-9_]*)?[ \t]*;", re.M)

LAYER_NAMES = {0: "L0 基础", 1: "L1 契约", 2: "L2 中层",
               3: "L3 中上层", 4: "L4 高层", 5: "L5 业务"}


def layer_of_module(mod: str) -> int | None:
    for prefix, layer in MODULE_LAYERS:
        if mod == prefix or mod.startswith(prefix + "."):
            return layer
    return None


def scan() -> tuple[int, list[str], list[str]]:
    """返回 (扫描文件数, 落层违规, 越层引用违规)。"""
    file_count = 0
    mislayered: list[str] = []
    upward: list[str] = []

    for path in sorted(SRC.rglob("*")):
        if path.suffix not in {".cppm", ".cpp"}:
            continue
        rel = path.relative_to(SRC).as_posix()
        parts_all = rel.split("/")
        top = parts_all[0]
        if top not in DIR_LAYERS:
            continue  # protobuf 生成代码等
        file_count += 1
        layer_dir = top
        if top == "component":
            sub = parts_all[1] if len(parts_all) > 2 else ""
            if sub not in COMPONENT_LAYERS:
                mislayered.append(
                    f"{rel}: component/ 下只允许 {'/'.join(COMPONENT_LAYERS)} 子目录")
                continue
            layer_dir = f"component/{sub}"
        text = path.read_text(encoding="utf-8", errors="replace")
        m = MODULE_RE.search(text)
        if not m:
            continue  # 无模块声明（服务 main.cpp 等）不归属模块层
        mod = m.group(1)
        if top == "server":
            parts = rel.split("/")
            if len(parts) >= 3 and parts[2] in ("core", "app"):
                svc, kind = parts[1], parts[2]
                expected = f"gb.server.{svc}.{kind}"
                # 模块根只允许主接口 <svc>_<kind>.cppm；分片文件必须进各自的分片子目录（子目录内直接用 <分片>*.cppm/.cpp）
                if len(parts) == 4 and parts[3] != f"{svc}_{kind}.cppm":
                    mislayered.append(
                        f"{rel}: 分片文件应放进 server/{svc}/{kind}/<分片>/ 子目录，不要平铺在模块根")
            else:
                expected = None
                mislayered.append(
                    f"{rel}: server 下模块文件须收敛到 server/<svc>/{core,app}/... 目录")
        elif top == "component":
            expected = COMPONENT_LAYERS[parts_all[1]][1]
        else:
            expected = DIR_LAYERS[top][1]
        if expected is not None and not (mod == expected or mod.startswith(expected + ".")):
            mislayered.append(f"{rel}: 模块 {mod} 应在 {expected}.* 目录层（当前 {layer_dir}/）")
        src_layer = layer_of_module(mod)
        if src_layer is None:
            continue
        for im in IMPORT_RE.finditer(text):
            target = im.group(1)
            tgt_layer = layer_of_module(target)
            if tgt_layer is None:
                continue  # 标准库/第三方模块
            if tgt_layer > src_layer:
                line = text.count("\n", 0, im.start()) + 1
                upward.append(
                    f"{rel}:{line}: {LAYER_NAMES[src_layer]} 不得 import "
                    f"{LAYER_NAMES[tgt_layer]} 的 {target}")
    return file_count, mislayered, upward


TARGET_LAYERS: dict[str, int] = {
    "gb_base": 0,
    "gb_contracts": 1,
    "gb_net": 2,
    "gb_script": 2,
    "gb_mw_redis": 2,
    "gb_mw_postgres": 2,
    "gb_mw_nats": 2,
    "gb_mw_etcd": 2,
    "gb_mw_mongodb": 2,
    "gb_runtime": 3,
    "gb_assembly": 4,
    "gb_proto": 0,  # 生成代码，不计入分层
}

LINK_RE = re.compile(r"target_link_libraries\s*\(\s*([^\s\)]+)([^)]*)\)", re.S)
KEYWORDS = {"PUBLIC", "PRIVATE", "INTERFACE"}


def _resolve_target(name: str) -> tuple[str, int] | None:
    """返回 (展示名, 层号)；无法映射的 CMake 变量/外部库跳过。"""
    if name.startswith("${"):
        inner = name[2:-1]
        if inner == "_core":
            return "gb_server_*_core", 5
        if inner == "_app":
            return "gb_server_*_app", 5
        return None
    if name.startswith("gb_server_") and name.endswith("_core"):
        return name, 5
    if name.startswith("gb_server_") and name.endswith("_app"):
        return name, 5
    layer = TARGET_LAYERS.get(name)
    if layer is None:
        return None
    return name, layer


def scan_cmake_links(paths: list[Path] | None = None) -> list[str]:
    """检查 CMake 链接方向；服务 core 最高只可依赖 L3（不得链接 L4 装配层）。"""
    if paths is None:
        paths = [ROOT / "cpp_services" / "CMakeLists.txt", ROOT / "cmake" / "gb_targets.cmake"]
    violations: list[str] = []
    for path in paths:
        if not path.is_file():
            continue
        text = path.read_text(encoding="utf-8", errors="replace")
        for m in LINK_RE.finditer(text):
            src = _resolve_target(m.group(1))
            if src is None:
                continue
            src_name, src_layer = src
            max_dep_layer = 3 if src_name.endswith("_core") else src_layer
            for dep in m.group(2).split():
                if dep in KEYWORDS or dep.startswith("$<"):
                    continue
                dst = _resolve_target(dep)
                if dst is None:
                    continue
                dst_name, dst_layer = dst
                if dst_layer > max_dep_layer:
                    line = text.count("\n", 0, m.start()) + 1
                    limit = "L3（core 不得依赖 L4 装配层）" if max_dep_layer == 3 else f"L{src_layer}"
                    try:
                        where = path.relative_to(ROOT).as_posix()
                    except ValueError:
                        where = path.as_posix()
                    violations.append(
                        f"{where}:{line}: "
                        f"CMake 链接 {src_name} -> {dst_name} 越界（上限 {limit}）")
    return violations


def main() -> int:
    ap = argparse.ArgumentParser(description="gb_server 分层依赖检查")
    ap.add_argument("--strict", action="store_true", help="出现违规时返回退出码 1")
    args = ap.parse_args()

    count, mislayered, upward = scan()
    cmake_violations = scan_cmake_links()
    print(f"扫描 cpp_services/：{count} 个模块文件")
    print("分层目录：base(L0) < contracts(L1) < component/{net,script,middleware}(L2) "
          "< runtime(L3) < assembly(L4) < server(L5)")

    print(f"\n[落层] 违规 {len(mislayered)} 条（应为 0）")
    for line in mislayered:
        print("  VIOLATION " + line)

    print(f"\n[越层] 低层 import 高层 {len(upward)} 条（应为 0）")
    for line in upward:
        print("  VIOLATION " + line)

    print(f"\n[链接] CMake 越层 target_link_libraries {len(cmake_violations)} 条（应为 0）")
    for line in cmake_violations:
        print("  VIOLATION " + line)

    violations = len(mislayered) + len(upward) + len(cmake_violations)
    print(f"\n结论：{'有违规' if violations else '无违规'}（violations={violations}）")
    return 1 if (args.strict and violations) else 0


if __name__ == "__main__":
    sys.exit(main())
