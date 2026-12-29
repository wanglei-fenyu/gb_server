#!/usr/bin/env python3
"""gb_server 分层依赖检查（防劣化守卫）。

物理目录即依赖层次（低层不得依赖高层，层内在各自目录内按主题分组）：

  L0 base/        基础层   gb.base.*        （define/log/misc/buffer/timer/ctrl/security/observability/msgpack）
  L1 contracts/   契约     gb.contracts     （被上层引用，不引用任何第一方模块）
  L2 net/         中层     gb.net.*
     script/      中层     gb.script.*
     middleware/  中层     gb.middleware.*
  L3 runtime/     中上层   gb.runtime.*     （worker/router/rpc/network/http/admin/app）
  L4 assembly/    高层     gb.assembly.*    （注册胶水 / Lua 绑定 / 中间件装配）
  L5 server/      业务层   gb.server.<svc>.{core,app}（目录 <svc>_core / <svc>_app）
  （protobuf/ 为生成代码，不参与检查）

本脚本检查两件事：
  1. 落层：每个 .cppm/.cpp 声明的模块前缀必须与所在目录层一致
     （例如 base/ 下只能出现 gb.base.*，runtime/ 下只能出现 gb.runtime.*）；
  2. 方向：import/export import 的目标层不得高于源文件所在层
     （例如 base/ 不得 import gb.runtime.* / gb.assembly.*）。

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

# 目录 -> (层号, 模块前缀)
DIR_LAYERS: dict[str, tuple[int, str]] = {
    "base": (0, "gb.base"),
    "contracts": (1, "gb.contracts"),
    "net": (2, "gb.net"),
    "script": (2, "gb.script"),
    "middleware": (2, "gb.middleware"),
    "runtime": (3, "gb.runtime"),
    "assembly": (4, "gb.assembly"),
    "server": (5, "gb.server"),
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
        top = rel.split("/", 1)[0]
        if top not in DIR_LAYERS:
            continue  # protobuf 生成代码等
        file_count += 1
        text = path.read_text(encoding="utf-8", errors="replace")
        m = MODULE_RE.search(text)
        if not m:
            continue  # 无模块声明（服务 main.cpp 等）不归属模块层
        mod = m.group(1)
        if top == "server":
            parts = rel.split("/")
            dirname = parts[1] if len(parts) > 1 else ""
            if dirname.endswith(("_core", "_app")):
                svc, kind = dirname.rsplit("_", 1)
                expected = f"gb.server.{svc}.{kind}"
            else:
                expected = f"gb.server.{dirname.removesuffix('_server')}"
        else:
            expected = DIR_LAYERS[top][1]
        if not (mod == expected or mod.startswith(expected + ".")):
            mislayered.append(f"{rel}: 模块 {mod} 应在 {expected}.* 目录层（当前 {top}/）")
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


def main() -> int:
    ap = argparse.ArgumentParser(description="gb_server 分层依赖检查")
    ap.add_argument("--strict", action="store_true", help="出现违规时返回退出码 1")
    args = ap.parse_args()

    count, mislayered, upward = scan()
    print(f"扫描 cpp_services/：{count} 个模块文件")
    print("分层目录：base(L0) < contracts(L1) < net|script|middleware(L2) "
          "< runtime(L3) < assembly(L4) < server(L5)")

    print(f"\n[落层] 违规 {len(mislayered)} 条（应为 0）")
    for line in mislayered:
        print("  VIOLATION " + line)

    print(f"\n[越层] 低层 import 高层 {len(upward)} 条（应为 0）")
    for line in upward:
        print("  VIOLATION " + line)

    violations = len(mislayered) + len(upward)
    print(f"\n结论：{'有违规' if violations else '无违规'}（violations={violations}）")
    return 1 if (args.strict and violations) else 0


if __name__ == "__main__":
    sys.exit(main())
