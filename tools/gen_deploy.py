#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""gen_deploy.py — 生成多实例部署目录（env + yml + exe + 启动脚本）。

服务清单（服务名、app_type、exe、cpp/go、监听端点类别）来自 tools/services.json，
与 resource/config/config.yml 的 service_types 对齐校验；本脚本不再单独维护一份服务表。
敏感信息只在 .env，config.yml 用 ${KEY} 引用；端口按 (服务类型, 实例号) 自动分块：
      port = port_bases[kind] + app_type * port_stride + (instance_id - 1)
    app_type 为连续 APP_TYPE 枚举值（1..64），每一类服务的实例号都从 1 开始，无需手工排端口；
    生成后仍校验端口全局唯一。

示例：启动 3 个 login
  python tools/gen_deploy.py --login 3
  python tools/gen_deploy.py --service login:3 --service gateway:2 --platform linux
  # C++ 与 Go 的 exe 目录不同时，分别指定，一次生成全部服务
  python tools/gen_deploy.py --login 3 --mail 1 --chat 1 \
      --bin-dir build/Debug/Debug/bin --go-bin-dir go_services/bin

输出（默认 out = deploy/）：
  deploy/
    resource/config/config.yml        # instances: 段按实例数生成；不再包含 groups（分组走 -g / -w 启动参数）
    resource/config/.env              # 共用敏感信息（从源 .env 拷贝）
    resource/config/message_ids.yml   # C++ 运行时必需，从源配置目录拷贝
    script/                      # Lua 脚本（config.yml 的 lua.dir: ../script）
    login1/  login-server(.exe)  .env  start.sh / start.bat
    login2/  ...
    login3/  ...
    gateway1/ ...
    start_all.sh / start_all.bat  # 一键全启（带 TERM 转发）
    stop_all.sh / stop_all.bat    # 一键优雅关闭
    README.md                    # 端口清单与启停说明

分组与权重（生成启动脚本时写入参数，不再写进 config.yml）：
  - `--group N`（默认 1）：生成的 game / gateway 实例都带 `-g N`；
  - `--weight N`（默认 1）：生成的 game 实例都带 `-w N`（机器性能权重，gateway 不需要）；
  - 需要每台不同时用 `--group-plan game:1,1,2`、`--weight-plan game:1,3,1` 覆盖
    （冒号后按实例号升序逐台给值，个数要与该服务实例数一致）。
  db 会从 etcd 在线 game 的 -w 实时汇总组权重、动态维护选组环。
"""
from __future__ import annotations

import argparse
import os
import re
import shutil
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from service_catalog import CatalogError, load_catalog  # noqa: E402
from env_source import EnvSourceError, parse_remote_spec, read_env_text  # noqa: E402

MAX_APP_TYPE = 64
KNOWN_KINDS = ("tcp", "kcp", "http", "admin", "go_http")

# 服务目录（tools/services.json）：名字、app_type、exe、cpp/go、监听端点类别、是否参与分组。
# 数组顺序即启动顺序；app_type 与 kinds 必须与 resource/config/config.yml 的 service_types 一致。
try:
    CATALOG = load_catalog()
except CatalogError as e:
    raise SystemExit(str(e))
SERVICES: dict[str, dict] = CATALOG["services"]
ORDER: list[str] = CATALOG["order"]
START_ORDER: list[str] = CATALOG["order"]
GROUP_KEYS: list[str] = CATALOG["group_keys"]
MAX_INSTANCE_ID: int = CATALOG["max_instance_id"]


def app_type_slot(app_type: int) -> int:
    """连续 APP_TYPE 直接作为端口分块槽位：1..MAX_APP_TYPE。"""
    if app_type <= 0 or app_type > MAX_APP_TYPE:
        raise SystemExit(f"非法 app_type: {app_type}（必须是 1..{MAX_APP_TYPE}）")
    return app_type


def read_port_config(config_path: Path) -> dict:
    """从源 config.yml 读取 port_stride / port_bases / service_types，校验与 SERVICES 一致。

    gen_deploy.py 不依赖第三方 YAML 库，这里只解析项目约定的固定写法；
    端口公式与 C++ ConfigLoader、Go loader 保持同一份事实来源。
    """
    text = config_path.read_text(encoding="utf-8")
    m = re.search(r"^port_stride:\s*(\d+)\s*$", text, re.M)
    if not m:
        raise SystemExit(f"{config_path} 缺少 port_stride")
    stride = int(m.group(1))
    if not 1 <= stride <= 1000:
        raise SystemExit(f"{config_path}: port_stride 非法 {stride}（应为 1..1000）")

    bases: dict[str, int] = {}
    in_bases = False
    for line in text.replace("\r\n", "\n").split("\n"):
        if line.startswith("port_bases:"):
            in_bases = True
            continue
        if in_bases:
            if line and not line[0].isspace():
                in_bases = False
            else:
                bm = re.match(r"\s+(tcp|kcp|http|admin|go_http):\s*(\d+)\s*$", line)
                if bm:
                    bases[bm.group(1)] = int(bm.group(2))
    if not bases:
        raise SystemExit(f"{config_path} 缺少 port_bases 端口基准表")

    # service_types.<app_type>: { name: xxx, kind: cpp|go, kinds: [...] }
    # 注意：config.yml 里还有其他「数字键 + 花括号」的段（service_types / instances 等），
    # 必须限定在 service_types: 段内解析，避免把别的段误当成服务类型。
    types: dict[int, dict] = {}
    in_types = False
    for line in text.replace("\r\n", "\n").split("\n"):
        if re.match(r"^service_types:\s*$", line):
            in_types = True
            continue
        if in_types:
            if line and not line[0].isspace():
                in_types = False  # 进入下一个顶层段
                continue
            tm = re.match(r"\s+(\d+):\s*\{([^}]*)\}", line)
            if not tm:
                continue
            app_type = int(tm.group(1))
            body = tm.group(2)
            nm = re.search(r"name:\s*([\w-]+)", body)
            km = re.search(r"kinds:\s*\[([^\]]*)\]", body)
            types[app_type] = {
                "name": nm.group(1) if nm else "",
                "kinds": [k.strip() for k in km.group(1).split(",") if k.strip()] if km else [],
            }
    if not types:
        raise SystemExit(f"{config_path} 缺少 service_types 表")

    for name, spec in SERVICES.items():
        st = types.get(spec["app_type"])
        if st is None:
            raise SystemExit(f"{config_path}: service_types 缺少 app_type={spec['app_type']}（{name}）")
        if st["name"] != name:
            raise SystemExit(f"{config_path}: service_types[{spec['app_type']}].name={st['name']}，与生成器 {name} 不一致")
        if set(st["kinds"]) != set(spec["kinds"]):
            raise SystemExit(
                f"{config_path}: service_types[{spec['app_type']}].kinds={st['kinds']}，"
                f"与生成器 {name} 的 {spec['kinds']} 不一致")
        for kind in spec["kinds"]:
            if kind not in bases:
                raise SystemExit(f"{config_path}: port_bases 缺少 {kind}（{name} 需要）")
    return {"stride": stride, "bases": bases, "types": types}


def port_of(app_type: int, kind: str, instance_id: int, cfg: dict) -> int:
    bases = cfg["bases"]
    stride = cfg["stride"]
    if kind not in bases:
        raise SystemExit(f"未知端点类别: {kind}")
    if not (1 <= instance_id <= MAX_INSTANCE_ID):
        raise SystemExit(f"实例号 {instance_id} 超出范围 1..{MAX_INSTANCE_ID}")
    port = bases[kind] + app_type_slot(app_type) * stride + (instance_id - 1)
    if not (1 <= port <= 65535):
        raise SystemExit(f"计算出的端口 {port} 超出范围")
    return port


def parse_env_text(text: str) -> dict[str, str]:
    """与 cpp_services/base/misc/misc-env_file.cpp、dotenv.go 相同的解析规则（简化版：只取键值）。"""
    out: dict[str, str] = {}
    for raw in text.replace("\r\n", "\n").split("\n"):
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        if line.startswith("export "):
            line = line[7:].strip()
        if "=" not in line:
            continue
        key, value = line.split("=", 1)
        key, value = key.strip(), value.strip()
        if value and value[0] in ('"', "'"):
            end = value.find(value[0], 1)
            if end >= 0:
                value = value[1:end]
        elif " #" in value:
            value = value.split(" #", 1)[0].strip()
        out[key] = value
    return out


def render_env(values: dict[str, str], header: str) -> str:
    lines = [header.rstrip(), ""]
    lines += [f"{k}={v}" for k, v in values.items()]
    return "\n".join(lines) + "\n"


def _replace_top_section(yml_text: str, section: str, block: list[str]) -> str:
    """替换 config.yml 的顶层段，保留其它段及段尾属于下一段的注释/空行。"""
    lines = yml_text.replace("\r\n", "\n").split("\n")
    start = None
    for i, line in enumerate(lines):
        if line.startswith(section + ":"):
            start = i
            break
    if start is None:
        raise SystemExit(f"config.yml 缺少 {section}: 段")
    end = len(lines)
    for j in range(start + 1, len(lines)):
        s = lines[j]
        if s and not s[0].isspace() and not s.lstrip().startswith("#"):
            end = j
            break
    while end > start + 1 and (not lines[end - 1].strip() or
                               lines[end - 1].lstrip().startswith("#")):
        end -= 1
    tail = lines[end:]
    if tail and tail[0].strip():
        block = block + [""]
    return "\n".join(lines[:start] + block + tail)


def replace_instances(yml_text: str, instances: dict[str, list[int]]) -> str:
    """替换 config.yml 的顶级 instances: 段（不依赖第三方 YAML 库）。"""
    block = ["instances:"]
    for name in ORDER:
        if name in instances and instances[name]:
            ids = ", ".join(str(v) for v in instances[name])
            block.append(f"  {name}: [{ids}]")
    return _replace_top_section(yml_text, "instances", block)


def parse_plan(spec: str, what: str) -> tuple[str, list[int]]:
    """解析 `--group-plan game:1,1,2` / `--weight-plan game:1,3,1`。"""
    if ":" not in spec:
        raise SystemExit(f"{what} 格式应为 服务名:值1,值2,...（实际 {spec!r}）")
    name, raw = spec.split(":", 1)
    name = name.strip()
    if name not in SERVICES:
        raise SystemExit(f"{what} 未知服务 {name!r}，可选: {', '.join(ORDER)}")
    if not SERVICES[name]["grouped"]:
        raise SystemExit(f"{what} 只对参与分组的服务（{', '.join(GROUP_KEYS)}）有意义，收到 {name!r}")
    values: list[int] = []
    for token in raw.split(","):
        token = token.strip()
        if not token:
            continue
        try:
            nums = [int(token)]
        except ValueError:
            raise SystemExit(f"{what} 含非法值 {token!r}（应为 1..100 的整数）") from None
        for v in nums:
            if not 1 <= v <= 100:
                raise SystemExit(f"{what} 的值 {v} 超出 1..100")
            values.append(v)
    if not values:
        raise SystemExit(f"{what} 没有给值")
    return name, values


def allocate(counts: dict[str, int], cfg: dict) -> tuple[dict[str, list[int]], dict[str, dict[int, dict[str, int]]], dict[int, str]]:
    """每类服务从 1 开始按序分配实例号；端口由 (类型, 实例号) 直接计算。"""
    used: dict[int, str] = {}
    instances: dict[str, list[int]] = {}
    ports: dict[str, dict[int, dict[str, int]]] = {}
    for name in ORDER:
        count = counts.get(name, 0)
        if count <= 0:
            continue
        if count > MAX_INSTANCE_ID:
            raise SystemExit(f"{name} 实例数 {count} 超过上限 {MAX_INSTANCE_ID}")
        spec = SERVICES[name]
        instances[name] = list(range(1, count + 1))
        ports[name] = {}
        for slot in instances[name]:
            chosen = {kind: port_of(spec["app_type"], kind, slot, cfg)
                      for kind in spec["kinds"]}
            label = f"{name}{slot}"
            for kind, port in chosen.items():
                if port in used:
                    raise SystemExit(f"端口冲突 {port} — {label}.{kind} 与 {used[port]}")
                used[port] = f"{label}.{kind}"
            ports[name][slot] = chosen
    return instances, ports, used


def copy_exe(bin_dirs: list[Path], exe: str, platform: str, dest: Path, link: bool) -> str:
    name = exe + (".exe" if platform == "windows" else "")
    src = None
    for bin_dir in bin_dirs:
        for candidate in (bin_dir / name, bin_dir / ("Debug/bin/" + name)):
            if candidate.exists():
                src = candidate
                break
        if src is not None:
            break
    if src is None:
        # exe 尚未编译：仍返回预期文件名，保证启动脚本可用，由 README 提示补齐
        return name
    target = dest / name
    if link:
        if target.exists() or target.is_symlink():
            target.unlink()
        try:
            target.symlink_to(src.resolve())
        except OSError:
            shutil.copy2(src, target)
    else:
        shutil.copy2(src, target)
        if platform != "windows":
            target.chmod(target.stat().st_mode | 0o111)
    # Windows 下 mimalloc 采用 shared override + win_redirect，运行时需要
    # mimalloc*.dll 与 mimalloc-redirect.dll 位于 exe 同目录；CMake 已将其拷到 src.parent
    if platform == "windows":
        for dll in src.parent.glob("mimalloc*.dll"):
            shutil.copy2(dll, dest / dll.name)
    return name


def write_text_exact(path: Path, text: str):
    """精确写入文本，不做换行转换（.bat 必须恰好是 CRLF，不能变成 CRCRLF）。"""
    with path.open("w", encoding="utf-8", newline="") as f:
        f.write(text)


def write_control_scripts(out: Path, all_starts: list[tuple[str, str]], platform: str,
                          cfg: dict, admin_ports: list[int], exe_names: list[str]):
    """生成 start_all / stop_all 一键启停脚本。"""
    ordered = sorted(all_starts, key=lambda item: (START_ORDER.index(item[0].rstrip("0123456789")), item[0]))
    ports_arg = ",".join(str(p) for p in admin_ports)
    # 用相对项目根的路径，部署目录拷到别的机器后仍可用（check_health.py 在仓库 tools/ 下）
    rel_health = "tools\\check_health.py" if platform == "windows" else "tools/check_health.py"
    health_cmd = f'python3 {rel_health} --ports {ports_arg}' if ports_arg else "(无 admin 端点)"

    if platform == "windows":
        lines = ["@echo off", ":: 由 tools/gen_deploy.py 生成：一键启动全部实例（每实例一个窗口）"]
        lines += [f'start "{label}" cmd /c ""%~dp0{label}\\{start}""' for label, start in ordered]
        lines += [
            "echo.",
            'echo All windows launched. Stop all: "%~dp0stop_all.bat"',
            f"echo Health check: {health_cmd.replace('python3 ', 'python ')}",
            "",
        ]
        write_text_exact(out / "start_all.bat", "\r\n".join(lines))
        ims = " ".join("/IM " + n for n in sorted(set(exe_names)))
        stop = [
            "@echo off",
            ":: 由 tools/gen_deploy.py 生成：停止全部实例",
            ":: Windows 控制台程序无法用 taskkill 发送优雅 TERM，只能 /F；",
            ":: 需要四阶段优雅关闭时请在各实例窗口按 Ctrl+C。",
            f"taskkill /F {ims} 2>nul",
            "echo Done.",
            "",
        ]
        write_text_exact(out / "stop_all.bat", "\r\n".join(stop))
        return

    start_lines = [
        "#!/bin/sh",
        "# 由 tools/gen_deploy.py 生成：一键启动全部实例（前台保持，Ctrl+C / TERM 优雅关闭）",
        "set -u",
        'DIR="$(cd "$(dirname "$0")" && pwd)"',
        'PIDS=""',
        'PIDS_FILE="$DIR/.pids"',
        'echo $$ > "$DIR/.start_all.pid"',
        "",
        "forward_term() {",
        '    echo "[start_all] 收到终止信号，向所有实例转发 SIGTERM ..."',
        '    for p in $PIDS; do kill -TERM "$p" 2>/dev/null || true; done',
        "    i=0",
        "    while [ $i -lt 15 ]; do",
        "        alive=0",
        '        for p in $PIDS; do kill -0 "$p" 2>/dev/null && alive=1; done',
        '        [ "$alive" -eq 0 ] && break',
        "        sleep 1",
        "        i=$((i + 1))",
        "    done",
        '    for p in $PIDS; do kill -KILL "$p" 2>/dev/null || true; done',
        '    rm -f "$PIDS_FILE" "$DIR/.start_all.pid"',
        "    exit 0",
        "}",
        "trap forward_term INT TERM",
        "",
    ]
    for label, start in ordered:
        start_lines.append(f'"$DIR/{label}/{start}" & PIDS="$PIDS $!"')
    start_lines += [
        "",
        'printf "%s\\n" "$PIDS" > "$PIDS_FILE"',
        'echo "[start_all] 已启动实例: $PIDS"',
        'echo "[start_all] 停止: $DIR/stop_all.sh"',
        f'echo "[start_all] 巡检: {health_cmd}"',
        "wait",
        "",
    ]
    (out / "start_all.sh").write_text("\n".join(start_lines), encoding="utf-8")
    (out / "start_all.sh").chmod(0o755)

    stop_lines = [
        "#!/bin/sh",
        "# 由 tools/gen_deploy.py 生成：一键优雅关闭全部实例",
        'DIR="$(cd "$(dirname "$0")" && pwd)"',
        'PIDS_FILE="$DIR/.pids"',
        'if [ -f "$DIR/.start_all.pid" ]; then',
        '    SPAWN="$(cat "$DIR/.start_all.pid")"',
        '    kill -TERM "$SPAWN" 2>/dev/null || true   # 触发 start_all.sh 的 trap 转发',
        "fi",
        'if [ ! -f "$PIDS_FILE" ]; then',
        '    echo "[stop_all] 未找到 $PIDS_FILE（可能已停止）。当前相关进程："',
        '    pgrep -af "$DIR/" || true',
        "    exit 0",
        "fi",
        'PIDS="$(cat "$PIDS_FILE")"',
        'for p in $PIDS; do kill -TERM "$p" 2>/dev/null || true; done',
        "i=0",
        "while [ $i -lt 15 ]; do",
        "    alive=0",
        '    for p in $PIDS; do kill -0 "$p" 2>/dev/null && alive=1; done',
        '    [ "$alive" -eq 0 ] && break',
        "    sleep 1",
        "    i=$((i + 1))",
        "done",
        'for p in $PIDS; do kill -KILL "$p" 2>/dev/null || true; done',
        'rm -f "$PIDS_FILE" "$DIR/.start_all.pid"',
        'echo "[stop_all] 已停止"',
        "",
    ]
    (out / "stop_all.sh").write_text("\n".join(stop_lines), encoding="utf-8")
    (out / "stop_all.sh").chmod(0o755)


def write_start_scripts(dest: Path, name: str, spec: dict, instance: str,
                        instance_id: int, platform: str, res_dir: Path, exe_name: str,
                        extra_args: list[str] | None = None):
    """C++ / Go 统一启动参数：-t <APP_TYPE> -i <实例号> -e <.env> -r <resource>，
    分组实例另加 -g <组号>（game 再加 -w <权重>）。"""
    res_arg = str(res_dir.resolve()).replace("\\", "/")
    extra = "".join(" " + a for a in (extra_args or []))
    if platform == "windows":
        write_text_exact(dest / "start.bat",
                         '@echo off\r\n'
                         'cd /d "%~dp0"\r\n'
                         f'"%~dp0{exe_name}" -t {spec["app_type"]} -i {instance_id} '
                         f'-e "%~dp0.env" -r "{res_arg}"{extra}\r\n')
    else:
        (dest / "start.sh").write_text(
            f'#!/bin/sh\nDIR="$(cd "$(dirname "$0")" && pwd)"\n'
            f'cd "$DIR"\n'
            f'exec "$DIR/{exe_name}" -t {spec["app_type"]} -i {instance_id} '
            f'-e "$DIR/.env" -r "{res_arg}"{extra}\n', encoding="utf-8")
        (dest / "start.sh").chmod(0o755)


def main() -> int:
    parser = argparse.ArgumentParser(description="生成多实例部署目录（env + yml + exe + 启动脚本）")
    for name in ORDER:
        parser.add_argument(f"--{name}", type=int, default=0, metavar="N",
                            help=f"启动 N 个 {name} 实例")
    parser.add_argument("--service", action="append", default=[], metavar="NAME:N",
                        help="通用写法，可重复；覆盖同名 --NAME 参数")
    parser.add_argument("--out", default="deploy", help="输出目录（默认 deploy/）")
    parser.add_argument("--config", default="resource/config/config.yml", help="源 config.yml")
    parser.add_argument("--env", default="",
                        help="源 .env（默认 <config 目录>/.env，缺失时用 .env.example；"
                             "也支持远端 host:/path 或 ssh://user@host[:port]/path）")
    parser.add_argument("--bin-dir", default="build/Debug/Debug/bin",
                        help="C++ 可执行文件目录（默认 build/Debug/Debug/bin）")
    parser.add_argument("--go-bin-dir", default="",
                        help="Go 可执行文件目录（默认依次查 --bin-dir 与 go_services/bin）")
    parser.add_argument("--platform", choices=["auto", "windows", "linux"], default="auto")
    parser.add_argument("--group", type=int, default=1, metavar="1..100",
                        help="生成的 game / gateway 实例的组号 -g（默认 1）")
    parser.add_argument("--weight", type=int, default=1, metavar="1..100",
                        help="生成的 game 实例的权重 -w（默认 1；gateway 不需要）")
    parser.add_argument("--group-plan", action="append", default=[], metavar="SVC:G1,G2,...",
                        help="按实例号升序逐台指定组号（优先于 --group），如 game:1,1,2")
    parser.add_argument("--weight-plan", action="append", default=[], metavar="SVC:W1,W2,...",
                        help="按实例号升序逐台指定 game 权重（优先于 --weight），如 game:1,3,1")
    parser.add_argument("--link", action="store_true", help="用符号链接代替拷贝 exe")
    parser.add_argument("--force", action="store_true", help="允许覆盖非空输出目录")
    args = parser.parse_args()
    if not 1 <= args.group <= 100 or not 1 <= args.weight <= 100:
        raise SystemExit("--group / --weight 必须在 1..100")

    platform = "windows" if (args.platform == "auto" and os.name == "nt") else (
        "linux" if args.platform == "auto" else args.platform)

    counts = {name: max(0, getattr(args, name)) for name in ORDER}
    for item in args.service:
        if ":" not in item:
            raise SystemExit(f"--service 格式应为 NAME:N，实际 {item!r}")
        name, n = item.split(":", 1)
        if name not in SERVICES:
            raise SystemExit(f"未知服务 {name!r}，可选: {', '.join(ORDER)}")
        counts[name] = int(n)
    if not any(counts.values()):
        counts["login"] = 3  # 默认示例：3 个 login

    root = Path(__file__).resolve().parent.parent
    config_src = (root / args.config).resolve() if not Path(args.config).is_absolute() else Path(args.config)
    if not config_src.exists():
        raise SystemExit(f"找不到源 config.yml: {config_src}")
    cfg = read_port_config(config_src)
    env_arg = args.env.strip()
    if not env_arg:
        env_src = config_src.parent / ".env"
        if not env_src.exists():
            env_src = config_src.parent / ".env.example"
        if not env_src.exists():
            raise SystemExit(f"找不到源 .env / .env.example: {env_src}")
        env_text, env_label = env_src.read_text(encoding="utf-8"), str(env_src)
    else:
        try:
            remote = parse_remote_spec(env_arg)
            if remote is not None:
                env_text, env_label = read_env_text(env_arg)
            else:
                env_src = Path(env_arg)
                if not env_src.is_absolute():
                    env_src = (root / env_src).resolve()
                if not env_src.exists():
                    env_src = config_src.parent / ".env.example"
                if not env_src.exists():
                    raise SystemExit(f"找不到源 .env / .env.example: {env_src}")
                env_text, env_label = env_src.read_text(encoding="utf-8"), str(env_src)
        except EnvSourceError as e:
            raise SystemExit(str(e))
    def resolve_dir(value: str) -> Path:
        p = Path(value)
        return p if p.is_absolute() else (root / p).resolve()

    cpp_bin_dir = resolve_dir(args.bin_dir)
    go_default_dir = root / "go_services/bin"
    if args.go_bin_dir:
        go_bin_dirs = [resolve_dir(args.go_bin_dir)]
        go_desc = str(go_bin_dirs[0])
    else:
        go_bin_dirs = [cpp_bin_dir, go_default_dir]
        go_desc = f"自动（{cpp_bin_dir} / {go_default_dir}）"

    out = Path(args.out)
    if not out.is_absolute():
        out = (root / out).resolve()
    if out.exists() and any(out.iterdir()) and not args.force:
        raise SystemExit(f"输出目录非空: {out}（加 --force 覆盖）")
    out.mkdir(parents=True, exist_ok=True)
    res_dir = out / "resource"
    cfg_dir = res_dir / "config"
    cfg_dir.mkdir(parents=True, exist_ok=True)

    instances, ports, used = allocate(counts, cfg)
    yml_text = config_src.read_text(encoding="utf-8")
    yml_text = replace_instances(yml_text, instances)
    (cfg_dir / "config.yml").write_text(yml_text, encoding="utf-8")

    group_plans = dict(parse_plan(spec, "--group-plan") for spec in args.group_plan)
    weight_plans = dict(parse_plan(spec, "--weight-plan") for spec in args.weight_plan)
    for plan_name, plans in (("--group-plan", group_plans), ("--weight-plan", weight_plans)):
        for svc, values in plans.items():
            want_n = counts.get(svc, 0)
            if len(values) != want_n:
                raise SystemExit(f"{plan_name} {svc} 给了 {len(values)} 个值，但 {svc} 实例数是 {want_n}")

    # C++ 启动时还会读 <resource>/config/message_ids.yml 与 <resource>/../script（lua.dir），
    # 少了会在 BootstrapConfig / Lua 加载阶段直接 fail-fast。
    ids_src = config_src.parent / "message_ids.yml"
    if not ids_src.exists():
        raise SystemExit(f"缺少消息编号清单: {ids_src}")
    shutil.copyfile(ids_src, cfg_dir / "message_ids.yml")
    script_src = root / "script"
    if not script_src.is_dir():
        raise SystemExit(f"找不到 Lua 脚本目录: {script_src}")
    shutil.copytree(script_src, out / "script", dirs_exist_ok=True)

    base_env = parse_env_text(env_text)
    for key in ("GB_INSTANCE_ID", "GB_ENV_FILE", "GB_CONFIG_FILE"):
        base_env.pop(key, None)
    (cfg_dir / ".env").write_text(
        render_env(base_env, "# 由 tools/gen_deploy.py 生成：共用敏感信息（不含实例号）"),
        encoding="utf-8")

    missing_exe: list[str] = []
    all_starts: list[tuple[str, str]] = []
    rows: list[str] = []
    admin_ports: list[int] = []
    exe_names: list[str] = []
    for name in ORDER:
        count = counts.get(name, 0)
        if count <= 0:
            continue
        spec = SERVICES[name]
        for index in range(count):
            slot = instances[name][index]
            label = f"{name}{slot}"
            dest = out / label
            dest.mkdir(parents=True, exist_ok=True)
            bin_dirs = go_bin_dirs if spec["kind"] == "go" else [cpp_bin_dir]
            exe_name = copy_exe(bin_dirs, spec["exe"], platform, dest, args.link)
            if not (dest / exe_name).exists():
                missing_exe.append(label + "/" + exe_name)

            instance_env = dict(base_env)
            instance_env["GB_INSTANCE_ID"] = str(slot)
            instance_env["GB_ENV_FILE"] = str((dest / ".env").resolve()).replace("\\", "/")
            instance_env["GB_CONFIG_FILE"] = str((cfg_dir / "config.yml").resolve()).replace("\\", "/")
            (dest / ".env").write_text(
                render_env(instance_env, f"# 由 tools/gen_deploy.py 生成：{label} 实例专属配置"),
                encoding="utf-8")
            extra_args: list[str] = []
            if spec.get("grouped"):
                gid = group_plans[spec["name"]][index] if spec["name"] in group_plans else args.group
                extra_args += ["-g", str(gid)]
                if spec["name"] == "game":
                    w = weight_plans[spec["name"]][index] if spec["name"] in weight_plans else args.weight
                    extra_args += ["-w", str(w)]
            write_start_scripts(dest, name, spec, label, slot, platform, res_dir, exe_name, extra_args)

            start_name = "start.bat" if platform == "windows" else "start.sh"
            all_starts.append((label, start_name))
            exe_names.append(exe_name)
            if "admin" in ports[name][slot]:
                admin_ports.append(ports[name][slot]["admin"])
            port_desc = " ".join(f"{k}={p}" for k, p in sorted(ports[name][slot].items()))
            if extra_args:
                port_desc += " " + " ".join(extra_args)
            rows.append(f"| {label} | {spec['app_type']} | {slot} | {port_desc} |")

    admin_ports = sorted(set(admin_ports))
    write_control_scripts(out, all_starts, platform, cfg, admin_ports, exe_names)

    readme = [
        "# 部署目录（由 tools/gen_deploy.py 生成）", "",
        f"- 平台：`{platform}`",
        f"- config.yml：`resource/config/config.yml`（instances 段由脚本生成；不含分组配置）",
        "- 同目录已带上 C++ 需要的 `message_ids.yml`，以及 `<部署目录>/script/`（Lua 脚本）",
        "- 分组：game / gateway 启动参数带 `-g <组号>`，game 另带 `-w <权重>`；"
        "db 从 etcd 在线 game 的 `-w` 实时汇总组权重，改分组/权重只需重启对应实例",
        f"- 共用敏感信息：`resource/config/.env`；每个实例目录下还有专属 `.env`（含 `GB_INSTANCE_ID`）",
        f"- 端口公式：`port = port_bases[kind] + app_type * {cfg['stride']} + (instance_id - 1)`，每类从 1 开始",
        f"- 端口参数来自源 `{config_src}`（`port_stride` / `port_bases`），已校验与 `service_types` 一致",
        f"- exe 来源：C++ `{cpp_bin_dir}`；Go `{go_desc}`",
        "", "## 实例端口清单", "",
        "| 实例 | app_type | instance_id | 端口 |", "|---|---|---|---|",
    ] + rows + [
        "", "## 启动 / 停止", "",
        f"- 全部启动：`{'start_all.bat' if platform == 'windows' else './start_all.sh'}`（按 {' → '.join(START_ORDER)} 顺序）",
        f"- 全部停止：`{'stop_all.bat' if platform == 'windows' else './stop_all.sh'}`",
        f"- 单个：进入 `login1/` 等目录，运行 `{'start.bat' if platform == 'windows' else './start.sh'}`",
        "- C++ 与 Go 服务统一带 `-t <APP_TYPE> -i <实例号> -e <实例 .env> -r <resource>`，"
        "game / gateway 另带 `-g`（game 另带 `-w`）；",
        "  Go 侧仍支持 `GB_CONFIG_FILE` / `GB_ENV_FILE` / `GB_INSTANCE_ID` 环境变量覆盖。",
        *(["- Linux：`start_all.sh` 前台 `wait`，收到 Ctrl+C / `kill -TERM` 会向全部实例转发 SIGTERM，",
           "  最多等待 15 秒后兜底 KILL；`.pids` / `.start_all.pid` 记录 pid，`stop_all.sh` 据此优雅关闭。"] if platform != "windows" else
          ["- Windows：`stop_all.bat` 用 `taskkill /F`；需要四阶段优雅关闭时请在各实例窗口按 Ctrl+C。"]),
        "", "## 启动后巡检", "",
        "在项目根目录执行（端口按上表 admin 列）：",
        (f"```bash\n{'python' if platform == 'windows' else 'python3'} "
         f"{'tools/check_health.py'} --ports {','.join(str(p) for p in admin_ports)}\n```")
        if admin_ports else "（未生成 admin 端点）",
        "",
    ]
    if missing_exe:
        readme += ["## 注意：以下 exe 未在 --bin-dir / --go-bin-dir 找到（启动脚本已生成，需自行补齐）", ""] + \
                  [f"- `{m}`" for m in missing_exe] + [""]
    (out / "README.md").write_text("\n".join(readme), encoding="utf-8")

    print(f"生成完成: {out}")
    print(f"源 .env: {env_label}")
    print(f"平台: {platform}  实例数: {sum(counts.values())}  端口数: {len(used)}  "
          f"port_stride={cfg['stride']}  port_bases={cfg['bases']}")
    for label, start in all_starts:
        print(f"  {label}/{start}")
    print(f"  {'start_all.bat + stop_all.bat' if platform == 'windows' else 'start_all.sh + stop_all.sh'}")
    if missing_exe:
        print("缺少 exe（用 --bin-dir / --go-bin-dir 指定）:")
        for m in missing_exe:
            print("  " + m)
    return 0


if __name__ == "__main__":
    sys.exit(main())
