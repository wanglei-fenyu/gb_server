#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""gen_deploy.py — 生成多实例部署目录（env + yml + exe + 启动脚本）。

与 C++ / Go 的配置体系完全对齐：
  - 敏感信息只在 .env，config.yml 用 ${KEY} 引用
  - 端口 = service_types[app_type][kind] + instance_id
  - 实例号由本脚本按「端口全局唯一」规则自动分配，避免多实例撞车

示例：启动 3 个 login
  python tools/gen_deploy.py --login 3
  python tools/gen_deploy.py --service login:3 --service gateway:1 --platform linux

输出（默认 out = deploy/）：
  deploy/
    res/config/config.yml        # 按实例数量生成的 yml（instances 段）
    res/config/.env              # 共用敏感信息（从源 .env 拷贝）
    login1/  login_server(.exe)  .env  start.sh / start.bat
    login2/  ...
    login3/  ...
    gateway1/ ...
    start_all.sh / start_all.bat
    README.md                    # 端口清单与启动说明
"""
from __future__ import annotations

import argparse
import os
import re
import shutil
import sys
from pathlib import Path

# service name -> (app_type, exe 名, kind, 基准端口表)
# 基准端口必须与 res/config/config.yml 的 service_types 一致。
SERVICES = {
    "login":    {"app_type": 8,   "exe": "login_server",   "kind": "cpp",
                 "bases": {"tcp": 10001, "http": 20001, "admin": 20091}},
    "gateway":  {"app_type": 128, "exe": "gateway_server", "kind": "cpp",
                 "bases": {"tcp": 10002, "admin": 20092}},
    "space":    {"app_type": 32,  "exe": "scene_server",   "kind": "cpp",
                 "bases": {"tcp": 10003, "admin": 20093}},
    "dbmgr":    {"app_type": 1,   "exe": "db_server",      "kind": "cpp",
                 "bases": {"tcp": 10004, "http": 20004, "admin": 20094}},
    "template": {"app_type": 256, "exe": "template-server", "kind": "go",
                 "bases": {"go_http": 18001}},
}
ORDER = ["login", "gateway", "space", "dbmgr", "template"]
KINDS = ["tcp", "http", "admin", "go_http"]


def parse_env_text(text: str) -> dict[str, str]:
    """与 src/misc/env_file.cpp、dotenv.go 相同的解析规则（简化版：只取键值）。"""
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


def replace_instances(yml_text: str, instances: dict[str, list[int]]) -> str:
    """替换 config.yml 的顶级 instances: 段（不依赖第三方 YAML 库）。"""
    lines = yml_text.replace("\r\n", "\n").split("\n")
    start = None
    for i, line in enumerate(lines):
        if line.startswith("instances:"):
            start = i
            break
    if start is None:
        raise SystemExit("config.yml 缺少 instances: 段")
    end = len(lines)
    for j in range(start + 1, len(lines)):
        s = lines[j]
        if s and not s[0].isspace() and not s.lstrip().startswith("#"):
            end = j
            break
    block = ["instances:"]
    for name in ORDER:
        if name in instances and instances[name]:
            ids = ", ".join(str(v) for v in instances[name])
            block.append(f"  {name}: [{ids}]")
    return "\n".join(lines[:start] + block + [""] + lines[end:])


def allocate(counts: dict[str, int]) -> tuple[dict[str, list[int]], dict[str, dict[int, dict[str, int]]], dict[int, str]]:
    """按顺序为每个实例分配 instance_id，保证展开后所有端口全局唯一。"""
    used: dict[int, str] = {}  # port -> 描述
    instances: dict[str, list[int]] = {}
    ports: dict[str, dict[int, dict[str, int]]] = {}
    for name in ORDER:
        count = counts.get(name, 0)
        if count <= 0:
            continue
        spec = SERVICES[name]
        instances[name] = []
        ports[name] = {}
        for index in range(count):
            slot = None
            for candidate in range(0, 1001):
                trial = {k: base + candidate for k, base in spec["bases"].items()}
                conflict = next((f"{p} <- {desc}" for p, desc in used.items() if p in trial.values()), None)
                if conflict:
                    continue
                if any(p < 1 or p > 65535 for p in trial.values()):
                    continue
                slot, chosen = candidate, trial
                break
            if slot is None:
                raise SystemExit(f"无法为 {name}[{index}] 分配不冲突的实例号（端口已用尽）")
            label = f"{name}{index + 1}"
            for kind, port in chosen.items():
                used[port] = f"{label}.{kind}"
            instances[name].append(slot)
            ports[name][slot] = chosen
    return instances, ports, used


def copy_exe(bin_dir: Path, exe: str, platform: str, dest: Path, link: bool) -> str:
    name = exe + (".exe" if platform == "windows" else "")
    src = bin_dir / name
    if not src.exists():
        # 允许 bin-dir 直接指向 exe 所在目录的父级或 build 根
        alt = bin_dir / ("Debug/bin/" + name)
        if alt.exists():
            src = alt
        else:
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
    return name


def write_start_scripts(dest: Path, name: str, spec: dict, instance: str,
                        slot: int, platform: str, res_dir: Path, exe_name: str):
    env_path = (dest / ".env").resolve()
    cfg_path = (res_dir / "config" / "config.yml").resolve()
    res_arg = str(res_dir.resolve()).replace("\\", "/")
    env_arg = str(env_path).replace("\\", "/")
    if spec["kind"] == "cpp":
        args = f'-t {spec["app_type"]} -i {slot} -e "{env_arg}" -r "{res_arg}"'
        if platform == "windows":
            (dest / "start.bat").write_text(
                f'@echo off\r\n"%~dp0{exe_name}" {args}\r\n', encoding="utf-8")
        else:
            (dest / "start.sh").write_text(
                f'#!/bin/sh\nDIR="$(cd "$(dirname "$0")" && pwd)"\n'
                f'exec "$DIR/{exe_name}" -t {spec["app_type"]} -i {slot} '
                f'-e "$DIR/.env" -r "{res_arg}"\n', encoding="utf-8")
            (dest / "start.sh").chmod(0o755)
    else:
        # Go 服务无 CLI：通过 GB_CONFIG_FILE / GB_ENV_FILE / GB_INSTANCE_ID 注入
        if platform == "windows":
            (dest / "start.bat").write_text(
                '@echo off\r\n'
                f'set "GB_CONFIG_FILE={cfg_path}"\r\n'
                f'set "GB_ENV_FILE={env_arg}"\r\n'
                f'set "GB_INSTANCE_ID={slot}"\r\n'
                f'"%~dp0{exe_name}"\r\n', encoding="utf-8")
        else:
            (dest / "start.sh").write_text(
                '#!/bin/sh\nDIR="$(cd "$(dirname "$0")" && pwd)"\n'
                f'export GB_CONFIG_FILE="{cfg_path}"\n'
                'export GB_ENV_FILE="$DIR/.env"\n'
                f'export GB_INSTANCE_ID={slot}\n'
                f'exec "$DIR/{exe_name}"\n', encoding="utf-8")
            (dest / "start.sh").chmod(0o755)


def main() -> int:
    parser = argparse.ArgumentParser(description="生成多实例部署目录（env + yml + exe + 启动脚本）")
    for name in ORDER:
        parser.add_argument(f"--{name}", type=int, default=0, metavar="N",
                            help=f"启动 N 个 {name} 实例")
    parser.add_argument("--service", action="append", default=[], metavar="NAME:N",
                        help="通用写法，可重复；覆盖同名 --NAME 参数")
    parser.add_argument("--out", default="deploy", help="输出目录（默认 deploy/）")
    parser.add_argument("--config", default="res/config/config.yml", help="源 config.yml")
    parser.add_argument("--env", default="", help="源 .env（默认 <config 目录>/.env，缺失时用 .env.example）")
    parser.add_argument("--bin-dir", default="build/Debug/Debug/bin", help="已编译可执行文件目录")
    parser.add_argument("--platform", choices=["auto", "windows", "linux"], default="auto")
    parser.add_argument("--link", action="store_true", help="用符号链接代替拷贝 exe")
    parser.add_argument("--force", action="store_true", help="允许覆盖非空输出目录")
    args = parser.parse_args()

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
    env_src = Path(args.env) if args.env else config_src.parent / ".env"
    if not env_src.is_absolute():
        env_src = (root / env_src).resolve()
    if not env_src.exists():
        env_src = config_src.parent / ".env.example"
    if not env_src.exists():
        raise SystemExit(f"找不到源 .env / .env.example: {env_src}")
    bin_dir = Path(args.bin_dir)
    if not bin_dir.is_absolute():
        bin_dir = (root / bin_dir).resolve()

    out = Path(args.out)
    if not out.is_absolute():
        out = (root / out).resolve()
    if out.exists() and any(out.iterdir()) and not args.force:
        raise SystemExit(f"输出目录非空: {out}（加 --force 覆盖）")
    out.mkdir(parents=True, exist_ok=True)
    res_dir = out / "res"
    cfg_dir = res_dir / "config"
    cfg_dir.mkdir(parents=True, exist_ok=True)

    instances, ports, used = allocate(counts)
    yml_text = config_src.read_text(encoding="utf-8")
    (cfg_dir / "config.yml").write_text(replace_instances(yml_text, instances), encoding="utf-8")

    base_env = parse_env_text(env_src.read_text(encoding="utf-8"))
    for key in ("GB_INSTANCE_ID", "GB_ENV_FILE", "GB_CONFIG_FILE"):
        base_env.pop(key, None)
    (cfg_dir / ".env").write_text(
        render_env(base_env, "# 由 tools/gen_deploy.py 生成：共用敏感信息（不含实例号）"),
        encoding="utf-8")

    missing_exe: list[str] = []
    all_starts: list[tuple[str, str]] = []
    rows: list[str] = []
    for name in ORDER:
        count = counts.get(name, 0)
        if count <= 0:
            continue
        spec = SERVICES[name]
        for index in range(count):
            slot = instances[name][index]
            label = f"{name}{index + 1}"
            dest = out / label
            dest.mkdir(parents=True, exist_ok=True)
            exe_name = copy_exe(bin_dir, spec["exe"], platform, dest, args.link)
            if not (dest / exe_name).exists():
                missing_exe.append(label + "/" + exe_name)

            instance_env = dict(base_env)
            instance_env["GB_INSTANCE_ID"] = str(slot)
            instance_env["GB_ENV_FILE"] = str((dest / ".env").resolve()).replace("\\", "/")
            instance_env["GB_CONFIG_FILE"] = str((cfg_dir / "config.yml").resolve()).replace("\\", "/")
            (dest / ".env").write_text(
                render_env(instance_env, f"# 由 tools/gen_deploy.py 生成：{label} 实例专属配置"),
                encoding="utf-8")
            write_start_scripts(dest, name, spec, label, slot, platform, res_dir, exe_name)

            start_name = "start.bat" if platform == "windows" else "start.sh"
            all_starts.append((label, start_name))
            port_desc = " ".join(f"{k}={p}" for k, p in sorted(ports[name][slot].items()))
            rows.append(f"| {label} | {spec['app_type']} | {slot} | {port_desc} |")

    if platform == "windows":
        (out / "start_all.bat").write_text(
            "@echo off\r\n" + "".join(
                f'start "{label}" cmd /c "%~dp0{label}\\{start}"\r\n' for label, start in all_starts),
            encoding="utf-8")
    else:
        (out / "start_all.sh").write_text(
            '#!/bin/sh\nDIR="$(cd "$(dirname "$0")" && pwd)"\n' +
            "".join(f'"$DIR/{label}/{start}" &\n' for label, start in all_starts) +
            "wait\n", encoding="utf-8")
        (out / "start_all.sh").chmod(0o755)

    readme = [
        "# 部署目录（由 tools/gen_deploy.py 生成）", "",
        f"- 平台：`{platform}`",
        f"- config.yml：`res/config/config.yml`（instances 段由脚本生成）",
        f"- 共用敏感信息：`res/config/.env`；每个实例目录下还有专属 `.env`（含 `GB_INSTANCE_ID`）",
        f"- 端口公式：`port = service_types[app_type][kind] + instance_id`，脚本已保证全局无冲突",
        "", "## 实例端口清单", "",
        "| 实例 | app_type | instance_id | 端口 |", "|---|---|---|---|",
    ] + rows + [
        "", "## 启动", "",
        f"- 全部：`{'start_all.bat' if platform == 'windows' else './start_all.sh'}`",
        f"- 单个：进入 `login1/` 等目录，运行 `{'start.bat' if platform == 'windows' else './start.sh'}`",
        "- 启动脚本会带 `-t <APP_TYPE> -i <实例号> -e <实例 .env> -r <res>`；",
        "  Go 服务改用 `GB_CONFIG_FILE` / `GB_ENV_FILE` / `GB_INSTANCE_ID` 环境变量。",
        "",
    ]
    if missing_exe:
        readme += ["## 注意：以下 exe 未在 --bin-dir 找到（启动脚本已生成，需自行补齐）", ""] + \
                  [f"- `{m}`" for m in missing_exe] + [""]
    (out / "README.md").write_text("\n".join(readme), encoding="utf-8")

    print(f"生成完成: {out}")
    print(f"平台: {platform}  实例数: {sum(counts.values())}  端口数: {len(used)}")
    for label, start in all_starts:
        print(f"  {label}/{start}")
    if missing_exe:
        print("缺少 exe（用 --bin-dir 指定）:")
        for m in missing_exe:
            print("  " + m)
    return 0


if __name__ == "__main__":
    sys.exit(main())
