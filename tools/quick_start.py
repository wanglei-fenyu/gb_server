#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""quick_start.py — 改脚本顶部的 LAYOUT，一键启动任意多个实例的一套服务。

服务类型清单（名字、app_type、可执行文件名、监听哪些端点、哪些服务参与分组）来自
tools/services.json，不写在本脚本里；LAYOUT 只维护两处参数：

    instances:                     每类服务要开哪些实例号
    groups:                        本脚本的布局便签：哪些 game / gateway 实例属同一组、每台 game 权重

注意：`groups:` 只存在于本脚本的 LAYOUT（和面板的布局 profile）里，用来生成启动参数，
不会写进 config.yml（config.yml 里已经没有任何分组配置）：
  - 组内每个 game / gateway 实例启动时加 `-g <组号>`（写到 etcd 组键，和同组实例组队）；
  - 组内每个 game 实例启动时加 `-w <该组权重>`（机器性能权重，db 汇总为组权重并按有效容量分流）。

脚本会做完整的事：
  1. 按 LAYOUT 校验（服务名、实例号、组内成员归属、端口冲突、exe 是否存在）；
  2. 把 LAYOUT 的 instances 同步写入独立的生成目录 resource/config/config.yml（其余沿用仓库根
     config.yml），不改动已入库的 resource/config/config.yml；
  3. 按端口公式展开每个实例的端点，按 db→game→scene→gateway→login→mail→chat 启动；
  4. 启动后校验每个实例「pid 存活 + 端口已监听」，偶发没起来的自动补起（有限次数），
     仍失败则明确报错，不会静默留一个 STALE 的 pid 记录；
  5. 记录 pid 到 .pids.json，支持 status / check / stop。

用法：
  python tools/quick_start.py                 # 等同 start
  python tools/quick_start.py plan            # 只打印展开清单，不启动
  python tools/quick_start.py start           # 生成配置并启动全部实例
  python tools/quick_start.py status          # 查看每个实例的存活状态
  python tools/quick_start.py check           # 巡检 admin/go_http 端点（--robot 追加全链路自测）
  python tools/quick_start.py stop            # 按 pid 精确停止本次启动的实例

选项：
  -t, --build-type TYPE   Debug / Release（默认 Debug）
  -o, --out DIR           生成目录（默认 tools/quickstart）
  -e, --env FILE          源 .env（默认 resource/config/.env；也支持远端
                          host:/path 或 ssh://user@host[:port]/path，经 ssh 拉取）
  -c, --config FILE       源 config.yml（默认 resource/config/config.yml）
  -b, --background        后台运行并写日志到项目根 logs/<服务名>/（Windows 默认开新窗口）
  --delay SEC             每个进程启动间隔（默认 0.3）
  --ready-timeout SEC     启动后等端口就绪的超时（默认 10，全部就绪会提前结束）
  --retries N             未就绪实例自动补起次数（默认 2）
  --robot                 check 时额外跑 start_robot 等价的全链路自测

前置：C++ 与 Go 的 exe 已编译、resource/config/.env 已配好，且 GB_ADVERTISE_IP 是
本机可达的具体 IP（不能是 0.0.0.0 / ::）。中间件自带重连，启动顺序不敏感。
"""
from __future__ import annotations

import argparse
import json
import os
import re
import socket
import struct
import subprocess
import sys
import time
from pathlib import Path

# ============================================================================
# ↓↓↓ 每次只需要改这里 ↓↓↓
# ============================================================================
LAYOUT = """
instances:
  db:      [1]
  game:    [1, 2]
  scene:   [1, 2]
  gateway: [1, 2]
  login:   [1]
  mail:    [1]
  chat:    [1]

groups:
  1: { weight: 1, game: [1, 2], gateway: [1, 2] }
"""
# ============================================================================
# ↑↑↑ 每次只需要改这里 ↑↑↑
# ============================================================================

# 服务目录（服务类型清单）放在 tools/services.json，quick_start / gen_deploy / server_panel
# 共用同一份；数组顺序就是启动顺序。读不到或内容有错时记下 CATALOG_ERROR，入口处再报。
from service_catalog import CatalogError, load_catalog
from env_source import EnvSourceError, parse_remote_spec, resolve_local
import readiness

CATALOG_ERROR = ""
try:
    CATALOG = load_catalog()
except CatalogError as e:
    CATALOG = {"path": "", "max_instance_id": 100, "order": [], "services": {},
               "group_keys": [], "categories": []}
    CATALOG_ERROR = str(e)
SERVICES: dict[str, dict] = CATALOG["services"]
START_ORDER: list[str] = CATALOG["order"]
# 参与分组的服务名（tools/services.json 的 grouped=true，目前是 game / gateway）：
# LAYOUT groups 的成员键，启动时 game/gateway 带 -g（game 另带 -w）。
GROUP_KEYS: list[str] = CATALOG["group_keys"]
MAX_INSTANCE_ID: int = CATALOG["max_instance_id"]
IS_WIN = os.name == "nt"
ROOT = Path(__file__).resolve().parent.parent


class LayoutError(Exception):
    pass


def _require_catalog() -> None:
    if CATALOG_ERROR:
        raise LayoutError(CATALOG_ERROR)


def parse_int_list(raw: str) -> list[int]:
    out = []
    for token in raw.split(","):
        token = token.strip()
        if not token:
            continue
        if not re.fullmatch(r"\d+", token):
            raise LayoutError(f"实例号列表含非法值 {token!r}")
        out.append(int(token))
    return out


def parse_groups_body(gid: int, body: str) -> dict:
    """解析单个组的 `{ weight: 1, game: [1], gateway: [1] }`；成员键必须来自服务目录。"""
    parts: list[str] = []
    depth, cur = 0, ""
    for ch in body:
        if ch == "[":
            depth += 1
        elif ch == "]":
            depth -= 1
        if ch == "," and depth == 0:
            parts.append(cur)
            cur = ""
        else:
            cur += ch
    parts.append(cur)

    g: dict = {}
    for part in parts:
        part = part.strip()
        if not part:
            continue
        m = re.match(r"([A-Za-z_][\w-]*)\s*:\s*(.+)$", part)
        if not m:
            raise LayoutError(f"groups.{gid} 无法解析: {part!r}")
        key, value = m.group(1), m.group(2).strip()
        if key == "weight":
            if not re.fullmatch(r"\d+", value):
                raise LayoutError(f"groups.{gid}.weight 必须是正整数，实际 {value!r}")
            g["weight"] = int(value)
        elif key in GROUP_KEYS:
            vm = re.fullmatch(r"\[([^\]]*)\]", value)
            if not vm:
                raise LayoutError(f"groups.{gid}.{key} 要写成 [1, 2] 这样的实例号数组")
            g[key] = parse_int_list(vm.group(1))
        else:
            raise LayoutError(
                f"groups.{gid} 有不认识的成员 {key!r}；参与分组的服务只有 {', '.join(GROUP_KEYS)}"
                "（见 tools/services.json 的 grouped）")
    if "weight" not in g:
        raise LayoutError(f"groups.{gid} 缺少 weight")
    for key in GROUP_KEYS:
        g.setdefault(key, [])
    return g


def parse_layout(text: str) -> tuple[dict[str, list[int]], dict[int, dict]]:
    """解析 LAYOUT 的 instances / groups 两段（不依赖第三方 YAML 库）。"""
    _require_catalog()
    instances: dict[str, list[int]] = {}
    groups: dict[int, dict] = {}
    section = ""
    for raw in text.replace("\r\n", "\n").split("\n"):
        line = raw.split("#", 1)[0].rstrip()
        if not line.strip():
            continue
        if not line[0].isspace() and line.rstrip().endswith(":"):
            section = line.strip()[:-1]
            continue
        if section == "instances":
            m = re.match(r"\s+([\w-]+):\s*\[([^\]]*)\]\s*$", line)
            if not m:
                raise LayoutError(f"instances 段无法解析: {line.strip()!r}")
            name, ids = m.group(1), parse_int_list(m.group(2))
            if name in instances:
                raise LayoutError(f"instances 段重复定义服务 {name}")
            instances[name] = ids
        elif section == "groups":
            m = re.match(r"\s+(\d+):\s*\{([^}]*)\}\s*$", line)
            if not m:
                raise LayoutError(f"groups 段无法解析: {line.strip()!r}")
            gid = int(m.group(1))
            if gid in groups:
                raise LayoutError(f"groups 段重复定义组 {gid}")
            groups[gid] = parse_groups_body(gid, m.group(2))
    if not instances:
        raise LayoutError("LAYOUT 缺少 instances 段")
    if not groups:
        raise LayoutError("LAYOUT 缺少 groups 段")
    return instances, groups


def read_port_config(path: Path) -> dict:
    """读取源 config.yml 的 port_stride / port_bases，并校验 service_types 与 services.json 对齐。"""
    _require_catalog()
    text = path.read_text(encoding="utf-8")
    m = re.search(r"^port_stride:\s*(\d+)\s*$", text, re.M)
    if not m:
        raise LayoutError(f"{path} 缺少 port_stride")
    stride = int(m.group(1))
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
        raise LayoutError(f"{path} 缺少 port_bases")

    # 只解析 service_types 段内的数字键，避免把其它数字键段当成服务类型。
    types: dict[int, dict] = {}
    in_types = False
    for line in text.replace("\r\n", "\n").split("\n"):
        if re.match(r"^service_types:\s*$", line):
            in_types = True
            continue
        if in_types:
            if line and not line[0].isspace():
                in_types = False
                continue
            tm = re.match(r"\s+(\d+):\s*\{([^}]*)\}", line)
            if tm:
                body = tm.group(2)
                nm = re.search(r"name:\s*([\w-]+)", body)
                km = re.search(r"kinds:\s*\[([^\]]*)\]", body)
                if nm:
                    types[int(tm.group(1))] = {
                        "name": nm.group(1),
                        "kinds": [k.strip() for k in km.group(1).split(",") if k.strip()] if km else [],
                    }
    for name, spec in SERVICES.items():
        st = types.get(spec["app_type"])
        if not st or st["name"] != name:
            raise LayoutError(
                f"service_types.{spec['app_type']} 应为 {name}，实际 {(st or {}).get('name')!r}；"
                "resource/config/config.yml 与 tools/services.json 不一致")
        if set(st["kinds"]) != set(spec["kinds"]):
            raise LayoutError(
                f"service_types.{spec['app_type']}.kinds={st['kinds']}，与 tools/services.json 里 "
                f"{name} 的 {spec['kinds']} 不一致")

    # worker: 每类服务的逻辑 Worker 数量（C++ 服务读取，1..64，缺省 1）。
    workers: dict[str, int] = {}
    lines = text.replace("\r\n", "\n").split("\n")
    for idx, raw in enumerate(lines):
        s = raw.split("#", 1)[0].rstrip()
        if not re.match(r"^worker:\s*(\{.*\})?\s*$", s):
            continue
        flow = re.match(r"^worker:\s*\{(.*)\}\s*$", s)
        if flow:
            for pair in flow.group(1).split(","):
                pair = pair.strip()
                if not pair:
                    continue
                kv = re.match(r"^([\w-]+)\s*:\s*(\d+)$", pair)
                if not kv:
                    raise LayoutError(f"{path} worker 段无法解析: {pair!r}")
                workers[kv.group(1)] = int(kv.group(2))
            break
        for line in lines[idx + 1:]:
            clean = line.split("#", 1)[0].rstrip()
            if clean and not clean[0].isspace():
                break
            if not clean.strip():
                continue
            m = re.match(r"^\s+([\w-]+):\s*(\d+)\s*$", clean)
            if not m:
                raise LayoutError(f"{path} worker 段无法解析: {clean.strip()!r}")
            workers[m.group(1)] = int(m.group(2))
        break
    for name, count in workers.items():
        if not 1 <= count <= 64:
            raise LayoutError(f"{path} worker.{name}={count} 超出 1..64")

    return {"stride": stride, "bases": bases, "workers": workers}


def validate(instances: dict[str, list[int]], groups: dict[int, dict], cfg: dict) -> None:
    """把容易改错的地方全部在启动前拦下来。"""
    _require_catalog()
    for name, ids in instances.items():
        if name not in SERVICES:
            raise LayoutError(f"未知服务 {name!r}，可选: {', '.join(START_ORDER)}")
        if not ids:
            raise LayoutError(f"instances.{name} 为空（不要的服务直接删掉该行）")
        if len(set(ids)) != len(ids):
            raise LayoutError(f"instances.{name} 实例号重复: {ids}")
        for i in ids:
            if not 1 <= i <= MAX_INSTANCE_ID:
                raise LayoutError(f"instances.{name} 的实例号 {i} 超出 1..{MAX_INSTANCE_ID}")
    for key in GROUP_KEYS:
        if not instances.get(key):
            raise LayoutError(f"{key} 必须配置（groups 依赖它）")

    owner: dict[str, dict[int, int]] = {key: {} for key in GROUP_KEYS}
    for gid, g in groups.items():
        if g["weight"] < 1:
            raise LayoutError(f"groups.{gid}.weight 必须 >= 1")
        for key in g:
            if key != "weight" and key not in GROUP_KEYS:
                raise LayoutError(
                    f"groups.{gid} 有不认识的成员 {key!r}；参与分组的服务只有 {', '.join(GROUP_KEYS)}")
        for key in GROUP_KEYS:
            members = g.get(key, [])
            if not members:
                raise LayoutError(f"groups.{gid}.{key} 不能为空（组里至少要有一个 {key}）")
            for i in members:
                if i not in instances.get(key, []):
                    raise LayoutError(
                        f"groups.{gid}.{key} 列了实例 {i}，但 instances.{key} 里没有它"
                        "（两处必须一致：端口表由 instances 生成，进程会变成孤儿）")
                if i in owner[key]:
                    raise LayoutError(f"{key}[{i}] 同时属于 group {owner[key][i]} 与 group {gid}")
                owner[key][i] = gid
    for key in GROUP_KEYS:
        for i in instances[key]:
            if i not in owner[key]:
                raise LayoutError(f"{key}[{i}] 未归属任何 group，登录后无法正常工作；请补进 groups")

    # 端口全局唯一（与 C++ ConfigLoader 的校验口径一致）。
    used: dict[int, str] = {}
    for name in START_ORDER:
        spec = SERVICES[name]
        for i in instances.get(name, []):
            for kind in spec["kinds"]:
                if kind not in cfg["bases"]:
                    raise LayoutError(f"port_bases 缺少 {kind}，但 {name} 需要它")
                port = cfg["bases"][kind] + spec["app_type"] * cfg["stride"] + (i - 1)
                label = f"{name}{i}.{kind}"
                if port in used:
                    raise LayoutError(f"端口冲突 {port} — {used[port]} 与 {label}")
                used[port] = label


def replace_section(text: str, section: str, block: list[str]) -> str:
    """替换 config.yml 的某个顶层段（保留其它段与注释）。"""
    lines = text.replace("\r\n", "\n").split("\n")
    start = next((i for i, l in enumerate(lines) if l.startswith(section + ":")), None)
    if start is None:
        raise LayoutError(f"config.yml 缺少 {section}: 段")
    end = len(lines)
    for j in range(start + 1, len(lines)):
        s = lines[j]
        if s and not s[0].isspace() and not s.lstrip().startswith("#"):
            end = j
            break
    # 段尾的空行和注释属于下一个配置段（例如 "# ---- 消息编号 ----"），
    # 替换时原样保留，不要跟着旧段一起删掉。
    while end > start + 1 and (not lines[end - 1].strip() or
                               lines[end - 1].lstrip().startswith("#")):
        end -= 1
    tail = lines[end:]
    if tail and tail[0].strip():
        block = block + [""]
    out = "\n".join(lines[:start] + block + tail)
    if not out.endswith("\n"):
        out += "\n"
    return out


def set_lua_dir(text: str, dir_value: str) -> str:
    """把 config.yml 的 lua.dir 改成 dir_value（保留其它配置与注释）。"""
    lines = text.replace("\r\n", "\n").split("\n")
    start = next((i for i, l in enumerate(lines) if l.startswith("lua:")), None)
    if start is None:
        raise LayoutError("config.yml 缺少 lua: 段")
    end = len(lines)
    for j in range(start + 1, len(lines)):
        s = lines[j]
        if s and not s[0].isspace() and not s.lstrip().startswith("#"):
            end = j
            break
    for j in range(start + 1, end):
        m = re.match(r"^(\s+)dir:\s*.*$", lines[j])
        if m:
            lines[j] = f"{m.group(1)}dir: {dir_value}"
            out = "\n".join(lines)
            return out if out.endswith("\n") else out + "\n"
    # 段里没写 dir 时补一行，缩进跟随段内其它键
    indent = "  "
    for j in range(start + 1, end):
        m = re.match(r"^(\s+)\w+:", lines[j])
        if m:
            indent = m.group(1)
            break
    lines.insert(start + 1, f"{indent}dir: {dir_value}")
    out = "\n".join(lines)
    return out if out.endswith("\n") else out + "\n"


def set_pg_sql_dir(text: str, dir_value: str) -> str:
    """把 config.yml 的 pgsql.sql_dir 改成 dir_value（指向仓库 resource/sql，保留其它配置与注释）。"""
    lines = text.replace("\r\n", "\n").split("\n")
    start = next((i for i, l in enumerate(lines) if l.startswith("pgsql:")), None)
    if start is None:
        raise LayoutError("config.yml 缺少 pgsql: 段")
    end = len(lines)
    for j in range(start + 1, len(lines)):
        s = lines[j]
        if s and not s[0].isspace() and not s.lstrip().startswith("#"):
            end = j
            break
    for j in range(start + 1, end):
        m = re.match(r"^(\s+)sql_dir:\s*.*$", lines[j])
        if m:
            lines[j] = f"{m.group(1)}sql_dir: \"{dir_value}\""
            out = "\n".join(lines)
            return out if out.endswith("\n") else out + "\n"
    raise LayoutError("config.yml 的 pgsql 段缺少 sql_dir 键")


def render_layout(instances: dict[str, list[int]], groups: dict[int, dict]) -> tuple[list[str], list[str]]:
    # 服务名对齐到最长名字（gateway）+ 冒号 + 一个空格，和脚本里手写的 LAYOUT 版式一致，
    # 这样面板把增删结果写回脚本时不会顺手把整段格式改掉。
    width = max((len(name) for name in START_ORDER), default=1) + 2
    inst_block = ["instances:"]
    for name in START_ORDER:
        if instances.get(name):
            key = name + ":"
            inst_block.append(f"  {key:<{width}}[{', '.join(str(v) for v in instances[name])}]")
    fmt = lambda xs: "[" + ", ".join(str(v) for v in xs) + "]"
    grp_block = ["groups:"]
    for gid in sorted(groups):
        g = groups[gid]
        members = ", ".join(f"{key}: {fmt(g.get(key, []))}" for key in GROUP_KEYS)
        grp_block.append(f"  {gid}: {{ weight: {g['weight']}, {members} }}")
    return inst_block, grp_block


def layout_text(instances: dict[str, list[int]], groups: dict[int, dict]) -> str:
    """把 instances / groups 渲染成文本（末尾带换行）。"""
    inst_block, grp_block = render_layout(instances, groups)
    return "\n".join(inst_block + [""] + grp_block) + "\n"


def save_script_layout(instances: dict[str, list[int]], groups: dict[int, dict]) -> str:
    """把布局写回本文件顶部的 LAYOUT（default 配置的落盘），并同步内存里的 LAYOUT。

    只替换 LAYOUT = \"\"\"...\"\"\" 这一个字符串块，保留其余源码和注释；写盘前先
    compile 一遍，语法不过不落盘。面板增减实例时用它，等价于手工改脚本顶部参数。
    """
    global LAYOUT
    path = Path(__file__).resolve()
    raw = path.read_bytes().decode("utf-8")
    newline = "\r\n" if "\r\n" in raw else "\n"
    text = raw.replace("\r\n", "\n")
    body = layout_text(instances, groups).rstrip("\n")
    literal = 'LAYOUT = """\n' + body + '\n"""'
    pattern = re.compile(r'^LAYOUT = """\n.*?\n"""', re.M | re.S)
    new_text, n = pattern.subn(lambda _m: literal, text, count=1)
    if n != 1:
        raise LayoutError("quick_start.py 里找不到 LAYOUT 文本块，无法写回布局")
    compile(new_text, str(path), "exec")
    if newline != "\n":
        new_text = new_text.replace("\n", newline)
    tmp = path.with_name(path.name + ".tmp")
    tmp.write_text(new_text, encoding="utf-8", newline="")
    os.replace(tmp, path)
    LAYOUT = "\n" + body + "\n"
    return layout_text(instances, groups)


def write_if_changed(path: Path, data: bytes) -> bool:
    """内容不同才写，且用临时文件原子替换。

    进程运行期间面板会反复生成配置；不能每次都截断重写共享的 config.yml /
    message_ids.yml / Lua 脚本，否则同一时刻正在启动的进程会读到半截文件。
    """
    try:
        if path.read_bytes() == data:
            return False
    except OSError:
        pass
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_name(f"{path.name}.{os.getpid()}.tmp")
    tmp.write_bytes(data)
    os.replace(tmp, path)
    return True


def materialize(out: Path, config_src: Path, env_src: Path,
                instances: dict[str, list[int]], groups: dict[int, dict]) -> Path:
    """生成独立 resource 目录：替换后的 config.yml + 共用 .env + 消息编号。

    config.yml 不再有 groups 段（分组只体现在启动参数 -g / -w），这里只重写 instances。
    """
    res_dir = out / "resource"
    cfg_dir = res_dir / "config"
    cfg_dir.mkdir(parents=True, exist_ok=True)

    # Lua 脚本不往生成目录里拷：这里直接把生成 config.yml 的 lua.dir 指回仓库的 script/
    # （相对 <resource> 的路径，例如 tools/quickstart/resource 就是 ../../../script），
    # 改脚本立即生效，也不用每次启动都同步一遍。
    script_src = ROOT / "script"
    if not script_src.is_dir():
        raise LayoutError(f"找不到 Lua 脚本目录: {script_src}")
    try:
        lua_dir = Path(os.path.relpath(script_src, res_dir)).as_posix()
    except ValueError:
        raise LayoutError(
            f"输出目录 {out} 与仓库不在同一个盘符，无法用相对路径引用 Lua 脚本；"
            "请用 -o 指到仓库所在磁盘内的目录") from None

    # SQL 迁移脚本同样不往生成目录里拷：把 pgsql.sql_dir 指回仓库的 resource/sql，
    # 改 SQL 文件立即生效，不用每次启动都同步一遍（与 lua.dir 同一套做法）。
    sql_src = ROOT / "resource" / "sql"
    if not sql_src.is_dir():
        raise LayoutError(f"找不到 SQL 迁移目录: {sql_src}")
    try:
        sql_dir = Path(os.path.relpath(sql_src, res_dir)).as_posix()
    except ValueError:
        raise LayoutError(
            f"输出目录 {out} 与仓库不在同一个盘符，无法用相对路径引用 SQL 目录") from None

    inst_block, _grp_block = render_layout(instances, groups)
    text = config_src.read_text(encoding="utf-8")
    text = replace_section(text, "instances", inst_block)
    text = set_lua_dir(text, lua_dir)
    text = set_pg_sql_dir(text, sql_dir)
    write_if_changed(cfg_dir / "config.yml", text.encode("utf-8"))

    env_file = env_src if env_src.exists() else env_src.with_name(".env.example")
    if not env_file.exists():
        raise LayoutError(f"找不到 .env / .env.example: {env_file}")
    env_bytes = env_file.read_bytes()
    write_if_changed(cfg_dir / ".env", env_bytes)

    # C++ 运行时还要读 <resource>/config/message_ids.yml（消息编号唯一事实源），
    # 生成目录必须补齐，否则 ServerApp::BootstrapConfig 会 fail-fast。
    ids_src = config_src.with_name("message_ids.yml")
    if ids_src.exists():
        write_if_changed(cfg_dir / "message_ids.yml", ids_src.read_bytes())
    else:
        raise LayoutError(f"缺少消息编号清单: {ids_src}")

    # 宣告地址必须是具体可达 IP（绑定位可以是 0.0.0.0）。
    values = {}
    for line in env_bytes.decode("utf-8").splitlines():
        m = re.match(r"\s*([A-Z0-9_]+)\s*=\s*(.*?)\s*$", line)
        if m and not line.lstrip().startswith("#"):
            values[m.group(1)] = m.group(2).strip('"').strip("'")
    adv = values.get("GB_ADVERTISE_IP", "")
    if adv in ("", "0.0.0.0", "::"):
        raise LayoutError(
            f".env 的 GB_ADVERTISE_IP={adv!r} 不可用于被连接；请填本机真实可达 IP")
    return res_dir


def exe_path(name: str, build_type: str) -> Path:
    spec = SERVICES[name]
    leaf = spec["exe"] + (".exe" if IS_WIN else "")
    if spec["kind"] == "cpp":
        return ROOT / "build" / build_type / build_type / "bin" / leaf
    return ROOT / "go_services" / "bin" / leaf


def expand(instances: dict[str, list[int]], groups: dict[int, dict], cfg: dict,
           res_dir: Path, build_type: str) -> list[dict]:
    """展开启动清单：每个分组实例按所在组生成 -g <组号>（game 另加 -w <组权重>）。"""
    owner: dict[str, dict[int, int]] = {key: {} for key in GROUP_KEYS}
    group_weight: dict[int, int] = {}
    for gid, g in groups.items():
        group_weight[gid] = int(g.get("weight", 1))
        for key in GROUP_KEYS:
            for i in g.get(key, []):
                owner[key][i] = gid
    rows = []
    for name in START_ORDER:
        spec = SERVICES[name]
        grouped = bool(spec.get("grouped"))
        for i in instances.get(name, []):
            ports = {k: cfg["bases"][k] + spec["app_type"] * cfg["stride"] + (i - 1)
                     for k in spec["kinds"]}
            exe = exe_path(name, build_type)
            gid = owner.get(name, {}).get(i, -1) if grouped else -1
            weight = group_weight.get(gid, 1) if grouped else 0
            args = ["-t", str(spec["app_type"]), "-i", str(i),
                    "-r", str(res_dir), "-e", str(res_dir / "config" / ".env")]
            if grouped and gid >= 0:
                args += ["-g", str(gid)]
                if name == "game":
                    args += ["-w", str(weight)]
            rows.append({
                "label": f"{name}{i}", "name": name, "instance": i,
                "group": gid, "weight": weight,
                "ports": ports, "exe": str(exe), "args": args,
            })
    return rows


def _group_and_weight(groups: dict[int, dict], key: str, iid: int) -> tuple[int, int]:
    for gid, g in (groups or {}).items():
        if iid in (g.get(key) or []):
            return gid, int(g.get("weight", 1))
    return -1, 1


def affected_by_group_change(old_groups: dict[int, dict], new_groups: dict[int, dict],
                             rows: list[dict]) -> list[str]:
    """分组成员/权重变了以后，哪些运行中的进程需要重启。

    分组与权重都是进程启动参数（-g / -w），而且 etcd 发现是实时的：
      - 只有「自己所在组变了」或「game 的权重变了」的实例需要重启，重写自己的 etcd 注册；
      - 同组其它 game/gateway、db 都不用重启：gateway→game、game→gateway、db 选址都实时读 etcd。
    rows 传变更后的展开结果，用它遍历所有实例标签。
    """
    out: list[str] = []
    for r in rows:
        name = r["name"]
        if not SERVICES.get(name, {}).get("grouped") or r["group"] < 0:
            continue
        old_gid, old_weight = _group_and_weight(old_groups, name, r["instance"])
        new_gid, new_weight = _group_and_weight(new_groups, name, r["instance"])
        if old_gid != new_gid or (name == "game" and old_weight != new_weight):
            if r["label"] not in out:
                out.append(r["label"])
    return out


def check_exes(rows: list[dict], build_type: str) -> None:
    missing = [r for r in rows if not Path(r["exe"]).exists()]
    if not missing:
        return
    kinds = {SERVICES[r["name"]]["kind"] for r in missing}
    lines = ["缺少可执行文件："]
    lines += [f"  {r['label']}: {r['exe']}" for r in missing]
    if "cpp" in kinds:
        lines.append(f"  C++ 先编译: cmake --build --preset conan-{build_type.lower()} --parallel")
    if "go" in kinds:
        lines.append("  Go 先编译: cd go_services && go build -o bin/<name>-server.exe ./cmd/<name>")
    raise LayoutError("\n".join(lines))


# ---------------------------------------------------------------------------
# 进程 / 端口探测：quick_start 与 server_panel 共用同一套实现。
# 就绪校验要高频轮询，Windows 上不能用 tasklist（每次起一个进程），改用 OpenProcess。
# 端口一律读系统监听表被动判断，不给被探测服务制造 accept/close 噪音。
# ---------------------------------------------------------------------------
if IS_WIN:
    import ctypes
    from ctypes import wintypes

    _k32 = ctypes.windll.kernel32
    _STILL_ACTIVE = 259


def pid_alive(pid: int) -> bool:
    if not pid or pid <= 0:
        return False
    if not IS_WIN:
        try:
            os.kill(pid, 0)
            return True
        except OSError:
            return False
    handle = _k32.OpenProcess(0x1000, False, int(pid))  # PROCESS_QUERY_LIMITED_INFORMATION
    if not handle:
        return False
    try:
        code = ctypes.c_ulong()
        return bool(_k32.GetExitCodeProcess(handle, ctypes.byref(code))) and code.value == _STILL_ACTIVE
    finally:
        _k32.CloseHandle(handle)


def port_open(port: int, host: str = "127.0.0.1", timeout: float = 0.15) -> bool:
    try:
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
            s.settimeout(timeout)
            return s.connect_ex((host, port)) == 0
    except OSError:
        return False


_ANY_HOST = {"0.0.0.0", "::", "127.0.0.1", "::1", "::ffff:127.0.0.1"}

if IS_WIN:
    _AF_INET = 2
    _AF_INET6 = 23
    _TCP_TABLE_OWNER_PID_LISTENER = 3  # 只含 LISTEN 项（4 会把已建立连接也读进来）
    _ERROR_INSUFFICIENT_BUFFER = 122

    class _MIB_TCPROW_OWNER_PID(ctypes.Structure):
        _fields_ = [
            ("dwState", wintypes.DWORD),
            ("dwLocalAddr", wintypes.DWORD),
            ("dwLocalPort", wintypes.DWORD),
            ("dwRemoteAddr", wintypes.DWORD),
            ("dwRemotePort", wintypes.DWORD),
            ("dwOwningPid", wintypes.DWORD),
        ]

    class _MIB_TCP6ROW_OWNER_PID(ctypes.Structure):
        _fields_ = [
            ("ucLocalAddr", ctypes.c_ubyte * 16),
            ("dwLocalScopeId", wintypes.DWORD),
            ("dwLocalPort", wintypes.DWORD),
            ("ucRemoteAddr", ctypes.c_ubyte * 16),
            ("dwRemoteScopeId", wintypes.DWORD),
            ("dwRemotePort", wintypes.DWORD),
            ("dwState", wintypes.DWORD),
            ("dwOwningPid", wintypes.DWORD),
        ]

    _iphlpapi = ctypes.windll.iphlpapi
    _iphlpapi.GetExtendedTcpTable.restype = wintypes.DWORD
    _iphlpapi.GetExtendedTcpTable.argtypes = [
        ctypes.c_void_p, ctypes.POINTER(wintypes.DWORD), wintypes.BOOL,
        wintypes.ULONG, ctypes.c_int, wintypes.ULONG,
    ]

    def listening_table() -> dict[int, set[str]] | None:
        """返回 {端口: {本地绑定地址}}（IPv4 + IPv6 的 LISTEN 项），查询失败返回 None。"""
        table: dict[int, set[str]] = {}
        for family, row_type in ((_AF_INET, _MIB_TCPROW_OWNER_PID),
                                 (_AF_INET6, _MIB_TCP6ROW_OWNER_PID)):
            size = wintypes.DWORD(0)
            ret = _iphlpapi.GetExtendedTcpTable(None, ctypes.byref(size), False,
                                                family, _TCP_TABLE_OWNER_PID_LISTENER, 0)
            if ret not in (0, _ERROR_INSUFFICIENT_BUFFER) or size.value == 0:
                continue
            buf = ctypes.create_string_buffer(size.value)
            ret = _iphlpapi.GetExtendedTcpTable(buf, ctypes.byref(size), False,
                                                family, _TCP_TABLE_OWNER_PID_LISTENER, 0)
            if ret != 0:
                continue
            count = ctypes.cast(buf, ctypes.POINTER(wintypes.DWORD)).contents.value
            offset = ctypes.sizeof(wintypes.DWORD)
            row_size = ctypes.sizeof(row_type)
            raw = buf.raw
            for i in range(count):
                chunk = raw[offset + i * row_size: offset + (i + 1) * row_size]
                if len(chunk) < row_size:
                    break
                row = row_type.from_buffer_copy(chunk)
                port = socket.ntohs(int(row.dwLocalPort) & 0xFFFF)
                if family == _AF_INET:
                    addr = socket.inet_ntoa(struct.pack("<I", int(row.dwLocalAddr)))
                else:
                    addr = socket.inet_ntop(socket.AF_INET6, bytes(row.ucLocalAddr))
                table.setdefault(port, set()).add(addr)
        return table
else:
    def listening_table() -> dict[int, set[str]] | None:
        """读 /proc/net/tcp{,6} 的 LISTEN 项（第 4 列 0A）；读不到（如 macOS）返回 None。"""
        table: dict[int, set[str]] = {}
        got = False
        for name in ("tcp", "tcp6"):
            path = Path("/proc/net") / name
            try:
                lines = path.read_text(encoding="ascii").splitlines()[1:]
                got = True
            except OSError:
                continue
            for line in lines:
                parts = line.split()
                if len(parts) < 4 or parts[3] != "0A":
                    continue
                try:
                    addr_hex, port_hex = parts[1].split(":")
                    port = int(port_hex, 16)
                    if name == "tcp":
                        addr = socket.inet_ntoa(struct.pack("<I", int(addr_hex, 16)))
                    else:
                        raw = b"".join(bytes.fromhex(addr_hex[j:j + 8])[::-1]
                                       for j in range(0, 32, 8))
                        addr = socket.inet_ntop(socket.AF_INET6, raw)
                except (ValueError, struct.error, OSError):
                    continue
                table.setdefault(port, set()).add(addr)
        return table if got else None


def port_listening(port: int, adv: str = "", table: dict[int, set[str]] | None = None) -> bool:
    """端口是否处于监听（通配地址、127.0.0.1 或 advertise_ip 上的监听都算）。

    用系统监听表被动判断，被探测服务不会收到连接；表不可用时退回 TCP connect 探测。
    """
    if adv in ("", "0.0.0.0", "::"):
        adv = ""
    if table is None:
        table = listening_table()
    if table is None:
        return port_open(port) or (bool(adv) and port_open(port, adv, timeout=0.3))
    return any(addr in _ANY_HOST or (bool(adv) and addr in (adv, f"::ffff:{adv}"))
               for addr in table.get(port, ()))


def load_pids(out: Path) -> dict:
    f = out / ".pids.json"
    if not f.exists():
        return {}
    try:
        return json.loads(f.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return {}


def save_pids(out: Path, data: dict) -> None:
    (out / ".pids.json").write_text(json.dumps(data, indent=2, ensure_ascii=False), encoding="utf-8")


def print_plan(rows: list[dict], out: Path, build_type: str) -> None:
    print(f"\n展开结果  [build={build_type}, out={out}]")
    print(f"{'实例':<12}{'组':<6}{'tcp':<9}{'kcp':<9}{'admin':<9}{'http':<9}{'go_http':<9}exe")
    print("-" * 100)
    for r in rows:
        p = r["ports"]
        cell = lambda k: str(p[k]) if k in p else "-"
        grp = str(r["group"]) if r["group"] >= 0 else "-"
        print(f"{r['label']:<12}{grp:<6}{cell('tcp'):<9}{cell('kcp'):<9}"
              f"{cell('admin'):<9}{cell('http'):<9}{cell('go_http'):<9}{Path(r['exe']).name}")
    print("-" * 100)
    print(f"共 {len(rows)} 个进程；分组通过启动参数 -g（game/gateway）/ -w（game）声明，"
          "db 从 etcd 在线 game 实时汇总组权重\n")


def window_title(r: dict) -> str:
    """窗口标题统一为「服务名+编号」，后面附主端口便于一眼排障。

    Windows 用 CREATE_NEW_CONSOLE 直接 Popen exe 时，控制台标题默认是可执行文件
    完整路径（黑窗口/tab 上全是 D:\\...\\xxx.exe，根本分不清实例）；这里改用
    cmd 的 title 命令显式命名，Windows Terminal 的标签会跟随控制台标题更新。
    """
    ports = r["ports"]
    if "admin" in ports:
        hint = f"admin {ports['admin']}"
    elif "go_http" in ports:
        hint = f"http {ports['go_http']}"
    elif "tcp" in ports:
        hint = f"tcp {ports['tcp']}"
    else:
        hint = ""
    return f"{r['label']} ({hint})" if hint else r["label"]


def prepare_run() -> tuple[Path, str, dict]:
    """一次启动批次的日志根、时间戳与子进程环境。

    日志统一收拢到项目根 logs/<服务名>/：进程自己按
    <service><instance>_<stamp>.log 写业务日志；编排层把 stdout/stderr
    （第三方库直接打 stderr 的内容）另存为 ..._<stamp>.console.log。
    GB_LOG_ROOT / GB_LOG_STAMP 让整批实例的日志落在同一目录、共用同一时间戳。
    """
    log_root = ROOT / "logs"
    log_root.mkdir(parents=True, exist_ok=True)
    stamp = time.strftime("%Y%m%d_%H%M%S", time.localtime())
    child_env = os.environ.copy()
    child_env["GB_LOG_ROOT"] = str(log_root)
    child_env["GB_LOG_STAMP"] = stamp
    return log_root, stamp, child_env


_LOCAL_PROCS: dict[tuple[int, int], subprocess.Popen] = {}


def _win_identity(pid: int) -> int | None:
    """进程创建时间（FILETIME），用于区分 PID 复用的同一数字。"""
    handle = _k32.OpenProcess(0x1000, False, int(pid))
    if not handle:
        return None
    try:
        created = wintypes.FILETIME()
        exited = wintypes.FILETIME()
        kernel = wintypes.FILETIME()
        user = wintypes.FILETIME()
        ok = _k32.GetProcessTimes(handle, ctypes.byref(created), ctypes.byref(exited),
                                  ctypes.byref(kernel), ctypes.byref(user))
        if not ok:
            return None
        return (int(created.dwHighDateTime) << 32) | int(created.dwLowDateTime)
    finally:
        _k32.CloseHandle(handle)


def _linux_identity(pid: int) -> str | None:
    """进程启动时刻（/proc/<pid>/stat 第 22 字段 starttime）。"""
    try:
        fields = Path(f"/proc/{pid}/stat").read_text(encoding="ascii").rsplit(")", 1)[1].split()
        return fields[19]
    except (OSError, IndexError):
        return None


def _win_image_path(pid: int) -> str | None:
    try:
        handle = _k32.OpenProcess(0x1000, False, int(pid))
        if not handle:
            return None
        try:
            buf = ctypes.create_unicode_buffer(1024)
            size = wintypes.DWORD(len(buf))
            if _k32.QueryFullProcessImageNameW(handle, 0, buf, ctypes.byref(size)):
                return buf.value
            return None
        finally:
            _k32.CloseHandle(handle)
    except Exception:
        return None


def _same_image(entry: dict) -> bool:
    """旧版 .pids.json（无 process_identity）的兼容判断：命令行/映像必须与记录 exe 一致。

    只用于升级前遗留的 pid 记录；新记录一律带 process_identity 精确核对，避免 PID 复用误杀。
    """
    pid = int(entry.get("pid") or 0)
    exe = str(entry.get("exe") or "")
    if not pid or not exe:
        return False
    if IS_WIN:
        image = _win_image_path(pid)
        return bool(image) and os.path.normcase(os.path.realpath(image)) == os.path.normcase(os.path.realpath(exe))
    try:
        first = Path(f"/proc/{pid}/cmdline").read_bytes().split(b"\0")[0].decode("utf-8", "replace")
    except OSError:
        return False
    if not first:
        return False
    try:
        return os.path.realpath(first) == os.path.realpath(exe) or os.path.basename(first) == os.path.basename(exe)
    except OSError:
        return False


def _process_identity(entry: dict) -> bool:
    """核对记录里的 pid 仍是当初启动的那个进程（创建时刻/PID 内建 starttime）。"""
    pid = int(entry.get("pid") or 0)
    if not pid:
        return False
    token = entry.get("process_identity")
    if token is None:
        return _same_image(entry)
    key = (pid, int(entry.get("started_at") or 0))
    proc = _LOCAL_PROCS.get(key)
    if proc is not None and proc.pid == pid and proc.poll() is None:
        # 本进程亲手启动且仍存活：子进程句柄本身即身份凭证；再核对一次以防极端复用。
        if IS_WIN:
            return _win_identity(pid) == token
        return _linux_identity(pid) == token
    if IS_WIN:
        return isinstance(token, int) and _win_identity(pid) == token
    return isinstance(token, str) and _linux_identity(pid) == token


def _record_process(r: dict, entry: dict, proc: subprocess.Popen) -> bool:
    """把子进程的创建身份写入 entry（随后随 .pids.json 落盘）。"""
    pid = proc.pid
    token = None
    for _ in range(20):
        token = _win_identity(pid) if IS_WIN else _linux_identity(pid)
        if token is not None:
            break
        time.sleep(0.01)
    entry["process_identity"] = token
    _LOCAL_PROCS[(pid, int(entry.get("started_at") or 0))] = proc
    return token is not None


def spawn_instance(r: dict, background: bool, stamp: str,
                   log_root: Path, child_env: dict) -> dict:
    """启动单个实例，返回 .pids.json 里的一条记录（这里不落盘）。

    面板逐实例启停和 CLI 整批启动共用这一条路径，pid/日志/环境语义一致。
    background=True 时不开窗口（后台进程 / 面板模式）。
    """
    new_console = IS_WIN and not background
    log_path: Path | None = None
    log = None
    if not new_console:
        console_dir = log_root / r["name"]
        console_dir.mkdir(parents=True, exist_ok=True)
        log_path = console_dir / f"{r['label']}_{stamp}.console.log"
        log = open(log_path, "a", encoding="utf-8")
    kwargs: dict = {"cwd": str(ROOT), "env": child_env}
    argv: str | list[str] = [r["exe"]] + r["args"]
    if IS_WIN:
        # 后台/面板模式不弹窗并脱离控制台；窗口模式开新控制台并改标题。
        kwargs["creationflags"] = (subprocess.CREATE_NO_WINDOW if background
                                   else subprocess.CREATE_NEW_CONSOLE)
    else:
        kwargs["start_new_session"] = True
    if new_console:
        # /s 剥掉最外层引号后原样执行；cmd 会等 exe 退出，故这里记录的
        # cmd pid 与 status/stop 的存活语义一致（stop 需按进程树杀）。
        inner = f"title {window_title(r)} && " + subprocess.list2cmdline(argv)
        argv = f'cmd.exe /d /s /c "{inner}"'
    if log:
        kwargs.update({"stdout": log, "stderr": subprocess.STDOUT, "stdin": subprocess.DEVNULL})
    try:
        proc = subprocess.Popen(argv, **kwargs)
    except OSError as e:
        raise LayoutError(f"启动 {r['label']} 失败: {e}") from e
    finally:
        if log:
            log.close()  # 子进程已继承句柄，父进程这份可以关掉
    entry = {
        "pid": proc.pid, "exe": r["exe"], "ports": r["ports"],
        "log": log_path.name if log_path else "",
        "console": str(log_path) if log_path else "",
        "stamp": stamp, "started_at": int(time.time()),
    }
    if not _record_process(r, entry, proc):
        print(f"  ! {r['label']} pid={proc.pid} 无法读取进程创建身份，将在停止/状态校验时按可执行映像核对")
    return entry


def _retry_spawn(row: dict, background: bool, stamp: str, log_root: Path, child_env: dict) -> dict:
    return spawn_instance(row, background, stamp, log_root, child_env)


def advertise_ip(out: Path) -> str:
    """从生成目录的 .env 读 GB_ADVERTISE_IP：部分服务（db 的 http）绑的是这个具体 IP。"""
    try:
        lines = (out / "resource" / "config" / ".env").read_text(encoding="utf-8").splitlines()
    except OSError:
        return ""
    for line in lines:
        m = re.match(r"\s*GB_ADVERTISE_IP\s*=\s*(.*?)\s*$", line)
        if m and not line.lstrip().startswith("#"):
            return m.group(1).strip('"').strip("'")
    return ""


def wait_ready(rows: list[dict], pids: dict[str, dict], timeout: float = 10.0,
               adv: str = "") -> list[str]:
    """等整批实例「pid 存活 + 该实例的 TCP 类端口都在监听」，返回始终没就绪的 label。

    Popen 成功不代表进程起来了：Windows 每实例开一个控制台时偶发窗口创建失败，
    cmd 会立刻退出（日志都没有），或者 exe 起来后监听失败又退出。只认 pid 会漏掉
    后一种，只认端口会在进程尚未启动时误判，所以两个条件都要满足。
    kcp 是 UDP 端口，TCP 监听表里查不到，必须排除；其余端口可能绑在 advertise_ip 上，
    判定要带 adv（监听表读不到时 port_listening 会退回 connect 探测）。
    """
    results = readiness.wait(rows, pids, timeout, adv, identity=_process_identity)
    return [r.label for r in results if not r.ready]


def ensure_started(rows: list[dict], pids: dict[str, dict], out: Path, background: bool,
                   stamp: str, log_root: Path, child_env: dict, timeout: float = 10.0,
                   retries: int = 2, adv: str = "", on_retry=None) -> list[str]:
    """启动后做就绪校验，没起来的实例按有限次数自动补起，返回最终仍失败的 label。

    pids 会被就地更新并同步落盘，调用方拿到的仍是同一份 pid 表。面板和 CLI 共用。
    """
    def stop_unready(entry: dict) -> bool:
        pid = int(entry.get("pid") or 0)
        if not _process_identity(entry):
            return False
        kill_tree(pid)
        return not pid_alive(pid)

    def report(label: str, entry: dict, attempt: int, reason: str = "") -> None:
        if on_retry:
            try:
                on_retry(label, entry, attempt, reason)
            except TypeError:
                on_retry(label, entry, attempt)
    results = readiness.ensure(
        rows, pids, out, lambda row: _retry_spawn(row, background, stamp, log_root, child_env),
        lambda data: save_pids(out, data), timeout=timeout, retries=retries, adv=adv,
        identity=_process_identity, stop=stop_unready, on_retry=report)
    return [r.label for r in results if not r.ready]


def start(rows: list[dict], out: Path, background: bool, delay: float,
          ready_timeout: float = 10.0, retries: int = 2) -> None:
    alive = readiness.live_entries(load_pids(out), identity=_process_identity)
    if alive:
        raise LayoutError(f"已有 {len(alive)} 个实例在运行；先执行 stop，或换 -o 目录")

    log_root, stamp, child_env = prepare_run()
    pids: dict[str, dict] = {}
    for r in rows:
        entry = spawn_instance(r, background, stamp, log_root, child_env)
        pids[r["label"]] = entry
        save_pids(out, pids)  # 逐个落盘，中途失败也能按记录 stop 掉已拉起的
        print(f"  + {r['label']:<12} pid={entry['pid']:<8} "
              f"ports={','.join(str(v) for v in r['ports'].values())}")
        if delay > 0:
            time.sleep(delay)
    print(f"\n已启动 {len(pids)} 个进程，pid 记录在 {out / '.pids.json'}")

    def on_retry(label: str, entry: dict, attempt: int, reason: str = "") -> None:
        print(f"  ~ {label:<12} {reason}，自动补起 pid={entry['pid']}（第 {attempt} 次）")

    failed = ensure_started(rows, pids, out, background, stamp, log_root, child_env,
                            ready_timeout, retries, adv=advertise_ip(out), on_retry=on_retry)
    if failed:
        results = readiness.check([r for r in rows if r["label"] in failed], pids, advertise_ip(out), identity=_process_identity)
        detail = [f"  {r.label}: pid={pids[r.label]['pid']} {r.describe()} "
                  f"日志={pids[r.label].get('console') or pids[r.label].get('log') or '-'}"
                  for r in results]
        raise LayoutError("启动后仍有实例未就绪（进程退出或端口未监听），自动补起也未成功：\n"
                          + "\n".join(detail))
    print("启动就绪校验通过：全部实例 pid 存活且端口已监听")
    if IS_WIN and not background:
        print("每个实例一个窗口，标题为 <服务名><编号> (端口)；优雅关闭请在窗口按 Ctrl+C")
    print(f"日志目录: {log_root}（<服务名>/<服务名><编号>_{stamp}.log）")
    print(f"后续: python tools/quick_start.py check | status | stop -o {out}")


def kill_tree(pid: int) -> None:
    """按进程树停止：Windows 用 taskkill /T（窗口模式的 pid 是 cmd，要带子进程），
    Linux/macOS 先向进程组发 SIGTERM，不保证立即退出，由调用方决定是否补 SIGKILL。"""
    if IS_WIN:
        subprocess.run(["taskkill", "/F", "/T", "/PID", str(pid)], capture_output=True)
    else:
        try:
            os.killpg(os.getpgid(pid), 15)
        except OSError:
            try:
                os.kill(pid, 15)
            except OSError:
                pass


def stop(out: Path) -> None:
    pids = load_pids(out)
    if not pids:
        print("没有记录中的进程")
        return
    for label, info in pids.items():
        pid = info["pid"]
        if not pid_alive(pid):
            print(f"  - {label:<12} pid={pid} 已退出")
            continue
        if not _process_identity(info):
            print(f"  - {label:<12} pid={pid} 身份无法核实或已复用；未停止")
            continue
        kill_tree(pid)
        print(f"  - {label:<12} pid={pid} 已停止")
    if not IS_WIN:
        time.sleep(1)
        for info in pids.values():
            try:
                if pid_alive(info["pid"]):
                    os.killpg(os.getpgid(info["pid"]), 9)
            except OSError:
                pass
    save_pids(out, {})
    print("完成。需要四阶段优雅关闭时，请在各窗口按 Ctrl+C（Linux 下本脚本已发 SIGTERM）")


def status(rows: list[dict], out: Path) -> None:
    pids = load_pids(out)
    print(f"{'实例':<12}{'状态':<10}{'pid':<10}{'端口':<24}日志")
    print("-" * 90)
    for r in rows:
        info = pids.get(r["label"])
        alive = bool(info and pid_alive(info["pid"]) and _process_identity(info))
        state = "RUNNING" if alive else ("STALE" if info else "NOT STARTED")
        ports = ",".join(str(v) for v in r["ports"].values())
        print(f"{r['label']:<12}{state:<10}{(str(info['pid']) if info else '-'):<10}"
              f"{ports:<24}{info.get('log', '') if info else ''}")
    print("-" * 90)
    running = sum(1 for r in rows if (i := pids.get(r["label"])) and pid_alive(i["pid"]) and _process_identity(i))
    print(f"{running}/{len(rows)} 在运行")


def probe_go(rows: list[dict]) -> tuple[int, list[str]]:
    """Go 服务探针响应是 {code,msg}，与 check_health.py 的 {status} 口径不同，单独探。"""
    import urllib.request
    bad = 0
    lines: list[str] = []
    for r in rows:
        if "go_http" not in r["ports"]:
            continue
        base = f"http://127.0.0.1:{r['ports']['go_http']}"
        for path, want in (("/healthz", "ok"), ("/readyz", "ready")):
            try:
                with urllib.request.urlopen(base + path, timeout=2) as resp:
                    body = json.loads(resp.read().decode("utf-8"))
                    ok = resp.status == 200 and body.get("msg") == want
            except Exception as e:  # noqa: BLE001 — 巡检需要把任何异常记成一条 FAIL
                ok, body = False, str(e)
            lines.append(f"  {'OK  ' if ok else 'FAIL'} {r['label']} {path} {'' if ok else body}")
            if not ok:
                bad += 1
    return bad, lines


def run_check(rows: list[dict], out: Path, run_robot: bool) -> tuple[int, list[str]]:
    """执行巡检，返回 (退出码, 输出行)。CLI 打印它，面板原样展示。"""
    lines: list[str] = []
    env = os.environ.copy()
    env["PYTHONIOENCODING"] = "utf-8"

    # C++ 走 admin 端点（check_health.py 的 {status} 口径）。
    admin_ports = sorted({r["ports"]["admin"] for r in rows if "admin" in r["ports"]})
    rc = 0
    if admin_ports:
        cmd = [sys.executable, str(ROOT / "tools" / "check_health.py"),
               "--ports", ",".join(str(p) for p in admin_ports)]
        proc = subprocess.run(cmd, cwd=str(ROOT), capture_output=True, text=True,
                              encoding="utf-8", errors="replace", env=env)
        rc = proc.returncode
        if proc.stdout:
            lines.extend(proc.stdout.rstrip("\n").split("\n"))
        if proc.stderr:
            lines.extend(proc.stderr.rstrip("\n").split("\n"))

    # Go 服务探针挂在 go_http 端点上，单独按 {code,msg} 口径巡检。
    lines.append("Go 服务探针:")
    bad, probe_lines = probe_go(rows)
    lines.extend(probe_lines)
    rc |= 1 if bad else 0
    if rc != 0 or not run_robot:
        return rc, lines

    login = next((r for r in rows if r["name"] == "login"), None)
    if not login:
        lines.append("未配置 login，跳过 robot")
        return rc, lines
    robot = ROOT / "go_services" / "bin" / ("robot.exe" if IS_WIN else "robot")
    if not robot.exists():
        lines.append(f"未找到 {robot}，跳过 robot")
        return rc, lines
    port = login["ports"]["go_http"]
    proc = subprocess.run([str(robot), "-login", f"http://127.0.0.1:{port}",
                           "-u", "robot", "-p", "robot_pass", "-n", "3"],
                          cwd=str(ROOT), capture_output=True, text=True,
                          encoding="utf-8", errors="replace", env=env)
    if proc.stdout:
        lines.extend(proc.stdout.rstrip("\n").split("\n"))
    if proc.stderr:
        lines.extend(proc.stderr.rstrip("\n").split("\n"))
    return proc.returncode, lines


def main() -> int:
    ap = argparse.ArgumentParser(description="按 LAYOUT 一键启动多实例服务")
    ap.add_argument("action", nargs="?", default="start",
                    choices=["start", "plan", "status", "check", "stop"])
    ap.add_argument("-t", "--build-type", default="Debug", choices=["Debug", "Release"])
    ap.add_argument("-o", "--out", default="tools/quickstart")
    ap.add_argument("-e", "--env", default="resource/config/.env",
                    help="源 .env（本地路径，或远端 host:/path / ssh://user@host[:port]/path）")
    ap.add_argument("-c", "--config", default="resource/config/config.yml")
    ap.add_argument("-b", "--background", action="store_true")
    ap.add_argument("--delay", type=float, default=0.3)
    ap.add_argument("--ready-timeout", type=float, default=10.0,
                    help="启动后等端口就绪的超时秒数（默认 10）")
    ap.add_argument("--retries", type=int, default=2,
                    help="未就绪实例自动补起次数（默认 2）")
    ap.add_argument("--robot", action="store_true", help="check 时追加全链路自测")
    args = ap.parse_args()

    def resolve(p: str) -> Path:
        q = Path(p)
        return q if q.is_absolute() else (ROOT / q).resolve()

    try:
        out = resolve(args.out)
        # stop 只依赖 .pids.json，不读 LAYOUT / 配置：就算 LAYOUT 刚改坏了也能先停掉。
        if args.action == "stop":
            stop(out)
            return 0
        instances, groups = parse_layout(LAYOUT)
        cfg = read_port_config(resolve(args.config))
        validate(instances, groups, cfg)
        out.mkdir(parents=True, exist_ok=True)
        res_dir = out / "resource"
        if args.action == "start":
            if parse_remote_spec(args.env) is not None:
                env_path, env_label = resolve_local(args.env, out)
                print(f"源 .env: {env_label} -> {env_path}")
            else:
                env_path = resolve(args.env)
            materialize(out, resolve(args.config), env_path, instances, groups)
        rows = expand(instances, groups, cfg, res_dir, args.build_type)
        if args.action == "start":
            check_exes(rows, args.build_type)
        print_plan(rows, out, args.build_type)
        if args.action == "start":
            if args.ready_timeout <= 0 or args.retries < 0:
                raise LayoutError("--ready-timeout 必须 > 0，--retries 必须 >= 0")
            start(rows, out, args.background, args.delay, args.ready_timeout, args.retries)
        elif args.action == "status":
            status(rows, out)
        elif args.action == "check":
            rc, lines = run_check(rows, out, args.robot)
            for line in lines:
                print(line)
            return rc
        return 0
    except (LayoutError, EnvSourceError) as e:
        print(f"[配置错误] {e}", file=sys.stderr)
        return 2
    except OSError as e:
        print(f"[IO 错误] {e}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
