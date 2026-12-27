#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""server_panel.py — gb_server 本地启服面板后端。

只监听 127.0.0.1，给 tools/panel_ui/index.html 提供 JSON 接口：
  GET  /api/state            实例状态（进程存活 + 端口监听 + 错误计数）
  GET  /api/logs             某个实例的日志尾部（级别/关键字过滤）
  GET  /api/layout           当前布局文本与可选的 profile 列表
  POST /api/start|stop|restart {label}        单实例操作
  POST /api/all/start|stop|restart            整批操作（按 db→game→scene→gateway→login→mail→chat）
  POST /api/check {robot}    巡检（admin 健康检查 + Go 探针，可附带 robot 自测）
  POST /api/layout/validate|save|apply        校验 / 另存 profile / 切换布局
  POST /api/layout/add {service,instance,group}  单独添加一个实例（启动它，按需重启相关进程）
  POST /api/layout/remove {label}             删除一个实例（停进程 + 从当前布局移除）
  POST /api/layout/group/move {label,group}   把某个 game / gateway 换到另一个组（写回布局，生成 -g 参数）
  POST /api/layout/groups/save {groups}       整表保存分组（改组、改权重、新建/删除组；仅布局便签）
  POST /api/open_log_dir {label}              打开该服务的日志目录
  POST /api/panel/quit       只退出面板，服务进程继续运行

进程管理复用 quick_start.py（布局解析、校验、物化配置、spawn_instance、kill_tree），
pid 仍记在 <out>/.pids.json，和命令行工具互通。面板不常驻状态：每次按 pid 是否存活、
端口是否监监听现算，关掉重开不会丢。

用法：
  python tools/server_panel.py [--port 8899] [-t Debug] [-o tools/quickstart]
                               [--no-browser] [--delay 0.3]
"""
from __future__ import annotations

import argparse
import json
import os
import re
import secrets
import shutil
import socket
import struct
import subprocess
import sys
import threading
import time
import traceback
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlparse

sys.path.insert(0, str(Path(__file__).resolve().parent))
import quick_start as qs  # noqa: E402

ROOT = qs.ROOT
TOOLS = ROOT / "tools"
UI_INDEX = TOOLS / "panel_ui" / "index.html"
PROFILES_DIR = TOOLS / "profiles"
LOG_ROOT = ROOT / "logs"
IS_WIN = qs.IS_WIN
PROFILE_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9_-]{0,31}$")

LEVELS = {"trace": 0, "debug": 1, "info": 2, "warn": 3, "warning": 3, "error": 4, "critical": 5}
CPP_LEVEL_RE = re.compile(r"^\[(trace|debug|info|warn|warning|error|critical)\]\|")
GO_SKIP_KEYS = {"level", "ts", "logger", "msg", "service", "app_type", "instance"}


class BusyError(Exception):
    """当前状态不允许这个操作（例如有实例在运行却要切换布局）。"""


# ---------------------------------------------------------------------------
# 进程与端口探测
# ---------------------------------------------------------------------------

if IS_WIN:
    import ctypes

    _k32 = ctypes.windll.kernel32
    STILL_ACTIVE = 259

    def pid_alive(pid: int) -> bool:
        """用 OpenProcess + GetExitCodeProcess 探活，避免每次轮询都起 tasklist。"""
        if not pid or pid <= 0:
            return False
        handle = _k32.OpenProcess(0x1000, False, int(pid))  # PROCESS_QUERY_LIMITED_INFORMATION
        if not handle:
            return False
        try:
            code = ctypes.c_ulong()
            return bool(_k32.GetExitCodeProcess(handle, ctypes.byref(code))) and code.value == STILL_ACTIVE
        finally:
            _k32.CloseHandle(handle)
else:

    def pid_alive(pid: int) -> bool:
        if not pid or pid <= 0:
            return False
        try:
            os.kill(pid, 0)
            return True
        except OSError:
            return False


def port_open(port: int, host: str = "127.0.0.1", timeout: float = 0.15) -> bool:
    try:
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
            s.settimeout(timeout)
            return s.connect_ex((host, port)) == 0
    except OSError:
        return False


# 只读系统监听表判断端口在不在监听：TCP connect 探测虽然简单，但每 2 秒轮询一次会让
# 被探测的服务反复 accept/close（C++ 网络层和 db 的日志里会不断冒出连接记录），
# 也相当于对 HTTP/admin 端点发了一堆空连接。只有系统表读不到时才退回 connect 探测。

_ANY_HOST = {"0.0.0.0", "::", "127.0.0.1", "::1", "::ffff:127.0.0.1"}

if IS_WIN:
    import ctypes
    from ctypes import wintypes

    _AF_INET = 2
    _AF_INET6 = 23
    _TCP_TABLE_OWNER_PID_LISTENER = 3  # 只含 LISTEN 项（4 是 OWNER_PID_CONNECTIONS，会把已建立连接也读进来）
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

    def _listening_table() -> dict[int, set[str]] | None:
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
    def _listening_table() -> dict[int, set[str]] | None:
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
        table = _listening_table()
    if table is None:
        return port_open(port) or (bool(adv) and port_open(port, adv, timeout=0.3))
    return any(addr in _ANY_HOST or (bool(adv) and addr in (adv, f"::ffff:{adv}"))
               for addr in table.get(port, ()))


# ---------------------------------------------------------------------------
# 日志解析
# ---------------------------------------------------------------------------

def read_tail(path: Path, limit_bytes: int = 256 * 1024) -> str:
    try:
        with open(path, "rb") as f:
            f.seek(0, os.SEEK_END)
            size = f.tell()
            f.seek(max(0, size - limit_bytes))
            return f.read().decode("utf-8", errors="replace")
    except OSError:
        return ""


def parse_log_line(raw: str) -> tuple[str, str]:
    """把一行日志统一成 (level, 展示文本)。

    C++ 文件日志: [info]|时间|t:线程|文件:行|消息
    Go   文件日志: {"level":"info","ts":"...","logger":"gb_go","msg":"...",...}
    """
    line = raw.rstrip("\r\n")
    if not line.strip():
        return "info", ""
    m = CPP_LEVEL_RE.match(line)
    if m:
        return m.group(1), line
    if line.lstrip().startswith("{"):
        try:
            obj = json.loads(line)
        except ValueError:
            return "info", line
        if isinstance(obj, dict) and "level" in obj:
            lvl = str(obj.get("level", "info")).lower()
            ts = str(obj.get("ts", ""))
            tm = re.search(r"T(\d{2}:\d{2}:\d{2}(?:\.\d+)?)", ts)
            when = tm.group(1) if tm else ""
            msg = str(obj.get("msg", ""))
            extra = []
            for k, v in obj.items():
                if k in GO_SKIP_KEYS:
                    continue
                if isinstance(v, (dict, list)):
                    v = json.dumps(v, ensure_ascii=False)
                extra.append(f"{k}={v}")
            text = f"{when}|{lvl}|{msg}" + (" " + " ".join(extra) if extra else "")
            return lvl, text
    return "info", line


def level_pass(level: str, want: str) -> bool:
    if want in ("", "all"):
        return True
    floor = {"warn": 3, "error": 4}.get(want, 0)
    return LEVELS.get(level.lower(), 2) >= floor


def count_errors(path: Path | None) -> int:
    if not path:
        return 0
    text = read_tail(path, 64 * 1024)
    n = 0
    for raw in text.splitlines()[-200:]:
        lvl, _ = parse_log_line(raw)
        if lvl in ("error", "critical"):
            n += 1
    return n


# ---------------------------------------------------------------------------
# 面板日志（pythonw 无控制台时用来排错）
# ---------------------------------------------------------------------------

def log_line(msg: str) -> None:
    try:
        d = LOG_ROOT / "_panel"
        d.mkdir(parents=True, exist_ok=True)
        with open(d / "panel.log", "a", encoding="utf-8") as f:
            f.write(time.strftime("%Y-%m-%d %H:%M:%S ") + msg.rstrip("\n") + "\n")
    except OSError:
        pass


# ---------------------------------------------------------------------------
# 布局 / profile
# ---------------------------------------------------------------------------

def profile_names() -> list[str]:
    names = ["default"]
    if PROFILES_DIR.is_dir():
        names += sorted(p.stem for p in PROFILES_DIR.glob("*.yml") if PROFILE_RE.match(p.stem))
    return names


def read_profile_text(name: str) -> str:
    if name == "default":
        return qs.LAYOUT.strip("\n") + "\n"
    if not PROFILE_RE.match(name or ""):
        raise qs.LayoutError(f"配置名非法: {name!r}（只允许字母、数字、_、-）")
    p = PROFILES_DIR / f"{name}.yml"
    if not p.exists():
        raise qs.LayoutError(f"找不到布局配置 {name!r}")
    return p.read_text(encoding="utf-8")


def read_advertise_ip(env_path: Path) -> str:
    """从 .env 取 GB_ADVERTISE_IP：部分 C++ 服务（db 的 http）只绑这个地址，
    探端口时 127.0.0.1 连不上，需要用它兜底。"""
    for p in (env_path, env_path.with_name(".env.example")):
        try:
            text = p.read_text(encoding="utf-8")
        except OSError:
            continue
        m = re.search(r"^\s*GB_ADVERTISE_IP\s*=\s*['\"]?([^'\"#\s]+)", text, re.M)
        if m:
            return m.group(1)
    return ""


class Panel:
    def __init__(self, host: str, port: int, out: Path, build_type: str,
                 config_path: Path, env_path: Path, delay: float):
        self.host = host
        self.port = port
        self.out = out
        self.build_type = build_type
        self.config_path = config_path
        self.env_path = env_path
        self.delay = delay
        self.lock = threading.RLock()
        self.last_check: dict | None = None
        self.token = self._load_or_create_token()
        self.advertise_ip = read_advertise_ip(env_path)
        self.active_profile = "default"
        state_file = out / ".panel.json"
        if state_file.exists():
            try:
                saved = json.loads(state_file.read_text(encoding="utf-8")).get("profile", "")
                if saved in profile_names():
                    self.active_profile = saved
            except (OSError, ValueError):
                pass

    def _load_or_create_token(self) -> str:
        """沿用生成目录里的令牌，面板重启后已经打开的页面不用刷新也能继续操作。"""
        path = self.out / ".panel_token"
        try:
            tok = path.read_text(encoding="utf-8").strip()
            if re.fullmatch(r"[0-9a-f]{32}", tok):
                return tok
        except OSError:
            pass
        tok = secrets.token_hex(16)
        try:
            self.out.mkdir(parents=True, exist_ok=True)
            tmp = path.with_name(path.name + ".tmp")
            tmp.write_text(tok, encoding="utf-8")
            os.replace(tmp, path)
        except OSError:
            pass
        return tok

    # -- 布局 ---------------------------------------------------------------

    def layout_text(self, profile: str | None = None) -> str:
        return read_profile_text(profile or self.active_profile)

    def parse_and_validate(self, text: str):
        if qs.CATALOG_ERROR:
            raise qs.LayoutError(qs.CATALOG_ERROR)
        instances, groups = qs.parse_layout(text)
        cfg = qs.read_port_config(self.config_path)
        qs.validate(instances, groups, cfg)
        rows = qs.expand(instances, groups, cfg, self.out / "res", self.build_type)
        return instances, groups, cfg, rows

    def _rows_or_raise(self) -> list[dict]:
        return self.parse_and_validate(self.layout_text())[3]

    def _find(self, rows: list[dict], label: str) -> dict:
        r = next((x for x in rows if x["label"] == label), None)
        if not r:
            raise qs.LayoutError(f"当前布局里没有实例 {label!r}")
        return r

    def _alive_pids(self) -> dict[str, dict]:
        pids = qs.load_pids(self.out)
        return {k: v for k, v in pids.items()
                if isinstance(v, dict) and pid_alive(int(v.get("pid") or 0))}

    def ensure_materialized(self) -> None:
        instances, groups, _, _ = self.parse_and_validate(self.layout_text())
        qs.materialize(self.out, self.config_path, self.env_path, instances, groups)

    def _save_profile_state(self) -> None:
        try:
            self.out.mkdir(parents=True, exist_ok=True)
            (self.out / ".panel.json").write_text(
                json.dumps({"profile": self.active_profile}, ensure_ascii=False, indent=2),
                encoding="utf-8")
        except OSError:
            pass

    # -- 日志文件定位 -------------------------------------------------------

    @staticmethod
    def _service_log(row: dict, entry: dict | None) -> Path | None:
        folder = LOG_ROOT / row["name"]
        if entry and entry.get("stamp"):
            p = folder / f"{row['label']}_{entry['stamp']}.log"
            if p.exists():
                return p
        if folder.is_dir():
            files = [p for p in folder.glob(f"{row['label']}_*.log")
                     if not p.name.endswith(".console.log")]
            if files:
                return max(files, key=lambda p: p.stat().st_mtime)
        return None

    @staticmethod
    def _console_log(row: dict, entry: dict | None) -> Path | None:
        if entry and entry.get("console"):
            p = Path(entry["console"])
            if p.exists():
                return p
        folder = LOG_ROOT / row["name"]
        if folder.is_dir():
            files = list(folder.glob(f"{row['label']}_*.console.log"))
            if files:
                return max(files, key=lambda p: p.stat().st_mtime)
        return None

    def pick_log(self, row: dict, entry: dict | None) -> Path | None:
        svc = self._service_log(row, entry)
        if svc and svc.stat().st_size > 0:
            return svc
        con = self._console_log(row, entry)
        if con and con.stat().st_size > 0:
            return con
        return svc or con

    # -- 状态 ---------------------------------------------------------------

    def collect_state(self) -> dict:
        cfg_error = None
        rows: list[dict] = []
        layout_view = None
        catalog = None
        workers_cfg: dict = {}
        try:
            instances, groups, cfg, rows = self.parse_and_validate(self.layout_text())
            workers_cfg = dict(cfg.get("workers", {}))
            layout_view = {
                "instances": {name: list(ids) for name, ids in instances.items()},
                "groups": [dict({"id": gid, "weight": g["weight"]},
                                **{key: list(g.get(key, [])) for key in qs.GROUP_KEYS})
                           for gid, g in sorted(groups.items())],
            }
            services_view = []
            for name in qs.START_ORDER:
                spec = qs.SERVICES[name]
                services_view.append({
                    "name": name,
                    "title": spec["title"],
                    "category": spec["category"],
                    "app_type": spec["app_type"],
                    "kind": spec["kind"],
                    "kinds": list(spec["kinds"]),
                    "grouped": spec["grouped"],
                    "watch_groups_of": list(spec["watch_groups_of"]),
                    "exe_exists": qs.exe_path(name, self.build_type).exists(),
                })
            catalog = {
                "stride": cfg["stride"],
                "bases": cfg["bases"],
                "workers": workers_cfg,
                "group_keys": list(qs.GROUP_KEYS),
                "categories": list(qs.CATALOG["categories"]),
                "services": services_view,
            }
        except (qs.LayoutError, OSError) as e:
            cfg_error = str(e)

        pids = qs.load_pids(self.out) if self.out.exists() else {}
        alive = {label: pid_alive(int(info.get("pid") or 0))
                 for label, info in pids.items() if isinstance(info, dict)}

        listening: dict[str, dict[str, bool]] = {}
        table = _listening_table()  # 一次状态请求只读一次监听表，顺序判断即可
        for r in rows:
            for kind, port in r["ports"].items():
                listening.setdefault(r["label"], {})[kind] = port_listening(port, self.advertise_ip, table)

        out_rows = []
        total_errors = 0
        now = time.time()
        for r in rows:
            label = r["label"]
            entry = pids.get(label)
            is_alive = bool(entry and alive.get(label))
            lmap = listening.get(label, {})
            ready = is_alive and bool(lmap) and all(lmap.values())
            log_path = self.pick_log(r, entry)
            errs = count_errors(log_path) if is_alive else 0
            total_errors += errs
            started = entry.get("started_at") if is_alive and entry else None
            out_rows.append({
                "label": label,
                "name": r["name"],
                "instance": r["instance"],
                "group": r["group"],
                "weight": r["weight"],
                "ports": r["ports"],
                "exe": r["exe"],
                "exe_exists": Path(r["exe"]).exists(),
                "alive": is_alive,
                "ready": ready,
                "state": "running" if ready else ("starting" if is_alive else "stopped"),
                "pid": entry["pid"] if is_alive and entry else None,
                "started_at": started,
                "uptime": int(now - started) if started else 0,
                "listening": lmap,
                "log_path": str(log_path) if log_path else "",
                "error_lines": errs,
                "workers": (workers_cfg.get(r["name"], 1)
                            if qs.SERVICES.get(r["name"], {}).get("kind") == "cpp" else 0),
            })

        return {
            "ok": True,
            "now": int(now),
            "out": str(self.out),
            "build_type": self.build_type,
            "advertise_ip": self.advertise_ip,
            "profile": self.active_profile,
            "profiles": profile_names(),
            "config_error": cfg_error,
            "layout": layout_view,
            "catalog": catalog,
            "rows": out_rows,
            "summary": {
                "total": len(out_rows),
                "running": sum(1 for r in out_rows if r["alive"]),
                "ready": sum(1 for r in out_rows if r["ready"]),
                "errors": total_errors,
            },
            "last_check": self.last_check,
        }

    # -- 日志查询 -----------------------------------------------------------

    def log_tail(self, label: str, lines: int, level: str, q: str) -> dict:
        rows = self._rows_or_raise()
        row = self._find(rows, label)
        entry = qs.load_pids(self.out).get(label)
        path = self.pick_log(row, entry)
        if not path or not path.exists():
            return {"ok": True, "label": label, "path": "", "lines": [], "missing": True}
        parsed = []
        for raw in read_tail(path).splitlines():
            lvl, text = parse_log_line(raw)
            if not text:
                continue
            if not level_pass(lvl, level or "all"):
                continue
            if q and q.lower() not in text.lower():
                continue
            parsed.append({"level": lvl, "text": text})
        lines = max(20, min(int(lines or 300), 2000))
        return {"ok": True, "label": label, "path": str(path), "lines": parsed[-lines:]}

    # -- 启停 ---------------------------------------------------------------

    def action_start_one(self, label: str) -> dict:
        with self.lock:
            rows = self._rows_or_raise()
            row = self._find(rows, label)
            pids = qs.load_pids(self.out)
            entry = pids.get(label)
            if entry and pid_alive(int(entry.get("pid") or 0)):
                raise BusyError(f"{label} 已在运行（pid={entry['pid']}）")
            pids = {k: v for k, v in pids.items() if pid_alive(int(v.get("pid") or 0))}
            qs.check_exes([row], self.build_type)
            self.ensure_materialized()
            log_root, stamp, child_env = qs.prepare_run()
            new = qs.spawn_instance(row, True, stamp, log_root, child_env)
            pids[label] = new
            qs.save_pids(self.out, pids)
            log_line(f"start {label} pid={new['pid']}")
            return {"ok": True, "message": f"已启动 {label}（pid={new['pid']}）", "started": [label]}

    def action_start_all(self) -> dict:
        with self.lock:
            rows = self._rows_or_raise()
            alive = self._alive_pids()
            todo = [r for r in rows if r["label"] not in alive]
            if not todo:
                return {"ok": True, "message": "全部实例已在运行", "started": []}
            qs.check_exes(todo, self.build_type)
            self.ensure_materialized()
            log_root, stamp, child_env = qs.prepare_run()
            started: list[str] = []
            for r in todo:
                new = qs.spawn_instance(r, True, stamp, log_root, child_env)
                alive[r["label"]] = new
                qs.save_pids(self.out, alive)
                started.append(r["label"])
                log_line(f"start {r['label']} pid={new['pid']}")
                if self.delay > 0:
                    time.sleep(self.delay)
            skipped = len(rows) - len(todo)
            msg = f"已启动 {len(started)} 个实例"
            if skipped:
                msg += f"，跳过已在运行的 {skipped} 个"
            return {"ok": True, "message": msg, "started": started}

    def _wait_dead(self, pid: int, timeout: float = 3.0) -> bool:
        deadline = time.time() + timeout
        while time.time() < deadline:
            if not pid_alive(pid):
                return True
            time.sleep(0.1)
        if not IS_WIN:
            try:
                os.killpg(os.getpgid(pid), 9)
            except OSError:
                try:
                    os.kill(pid, 9)
                except OSError:
                    pass
            time.sleep(0.2)
        return not pid_alive(pid)

    def action_stop_one(self, label: str) -> dict:
        with self.lock:
            pids = qs.load_pids(self.out)
            entry = pids.get(label)
            if not entry:
                return {"ok": True, "message": f"{label} 当前没有运行记录"}
            if pid_alive(int(entry.get("pid") or 0)):
                qs.kill_tree(int(entry["pid"]))
                self._wait_dead(int(entry["pid"]))
            pids.pop(label, None)
            qs.save_pids(self.out, pids)
            log_line(f"stop {label} pid={entry.get('pid')}")
            return {"ok": True, "message": f"已停止 {label}"}

    def action_stop_all(self) -> dict:
        with self.lock:
            pids = qs.load_pids(self.out)
            killed = 0
            for label, entry in pids.items():
                if not isinstance(entry, dict):
                    continue
                pid = int(entry.get("pid") or 0)
                if pid_alive(pid):
                    qs.kill_tree(pid)
                    self._wait_dead(pid)
                    killed += 1
                    log_line(f"stop {label} pid={pid}")
            qs.save_pids(self.out, {})
            return {"ok": True, "message": f"已停止 {killed} 个实例" if killed else "没有运行中的实例"}

    def action_restart_one(self, label: str) -> dict:
        with self.lock:
            self.action_stop_one(label)
            res = self.action_start_one(label)
            res["message"] = f"已重启 {label}"
            return res

    def action_restart_all(self) -> dict:
        with self.lock:
            self.action_stop_all()
            res = self.action_start_all()
            res["message"] = res.get("message", "").replace("已启动", "已重启")
            return res

    # -- 巡检 / 其他 --------------------------------------------------------

    def action_check(self, robot: bool) -> dict:
        with self.lock:
            rows = self._rows_or_raise()
            rc, lines = qs.run_check(rows, self.out, robot)
            res = {"at": int(time.time()), "rc": rc, "lines": lines, "robot": robot}
            self.last_check = res
            return {"ok": True, "result": res}

    def action_open_log_dir(self, label: str) -> dict:
        rows = self._rows_or_raise()
        row = self._find(rows, label) if label else None
        folder = LOG_ROOT / row["name"] if row else LOG_ROOT
        folder.mkdir(parents=True, exist_ok=True)
        if IS_WIN:
            os.startfile(str(folder))  # type: ignore[attr-defined]
        elif sys.platform == "darwin":
            subprocess.Popen(["open", str(folder)])
        else:
            subprocess.Popen(["xdg-open", str(folder)], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        return {"ok": True, "message": f"已打开 {folder}"}

    # -- 布局接口 -----------------------------------------------------------

    def layout_info(self, profile: str | None = None) -> dict:
        info = {
            "ok": True,
            "profile": self.active_profile,
            "profiles": profile_names(),
            "text": "",
            "error": None,
            "running": len(self._alive_pids()),
        }
        try:
            info["text"] = self.layout_text(profile)
        except qs.LayoutError as e:
            info["error"] = str(e)
        return info

    # -- 单实例增删 ---------------------------------------------------------

    def _layout_model(self):
        if qs.CATALOG_ERROR:
            raise qs.LayoutError(qs.CATALOG_ERROR)
        instances, groups = qs.parse_layout(self.layout_text())
        cfg = qs.read_port_config(self.config_path)
        qs.validate(instances, groups, cfg)
        return instances, groups, cfg

    @staticmethod
    def _copy_groups(groups: dict[int, dict]) -> dict[int, dict]:
        return {gid: dict({"weight": g["weight"]},
                          **{key: list(g.get(key, [])) for key in qs.GROUP_KEYS})
                for gid, g in groups.items()}

    @staticmethod
    def _norm_groups(groups: dict[int, dict]) -> dict[int, dict]:
        """统一成 {gid: {weight, <group_key>: [...]}}（有序列表），用于比较和落盘。"""
        return {gid: dict({"weight": int(g["weight"])},
                          **{key: sorted(int(x) for x in g.get(key, [])) for key in qs.GROUP_KEYS})
                for gid, g in groups.items()}

    def _persist_layout(self, instances: dict[str, list[int]], groups: dict[int, dict]) -> None:
        """把布局写回当前配置：default 回写 quick_start.py 的 LAYOUT，命名配置回写 profiles/<name>.yml。"""
        if self.active_profile == "default":
            qs.save_script_layout(instances, groups)
            return
        path = PROFILES_DIR / f"{self.active_profile}.yml"
        if not path.exists():
            raise qs.LayoutError(f"找不到布局配置 {self.active_profile!r}")
        inst_block, grp_block = qs.render_layout(instances, groups)
        old = path.read_text(encoding="utf-8")
        try:
            text = qs.replace_section(old, "instances", inst_block)
            text = qs.replace_section(text, "groups", grp_block)
        except qs.LayoutError:
            text = qs.layout_text(instances, groups)
        if not text.endswith("\n"):
            text += "\n"
        tmp = path.with_suffix(".yml.tmp")
        tmp.write_text(text, encoding="utf-8", newline="")
        tmp.replace(path)

    @staticmethod
    def _group_affected(old_groups: dict[int, dict], new_groups: dict[int, dict],
                        rows_after: list[dict]) -> list[str]:
        """分组成员/权重变化后要重启哪些实例（规则见 quick_start.affected_by_group_change）。

        分组和权重只落在进程启动参数 -g / -w 上，etcd 发现是实时的：
        只有自身组号或 game 权重变了的实例才需要重启，db 和同组其它实例都不用动。
        """
        return qs.affected_by_group_change(old_groups, new_groups, rows_after)

    def _is_running(self, label: str) -> bool:
        entry = qs.load_pids(self.out).get(label)
        return bool(entry and pid_alive(int(entry.get("pid") or 0)))

    def _wait_listen(self, row: dict, entry: dict, timeout: float = 3.0) -> bool:
        """等新实例的端口起来（或进程提前退出），避免重启依赖方后立刻去连还没监听的端口。"""
        def ports_up() -> bool:
            table = _listening_table()
            return all(port_listening(port, self.advertise_ip, table)
                       for port in row["ports"].values())

        deadline = time.time() + timeout
        while time.time() < deadline:
            if not pid_alive(int(entry["pid"])):
                return False
            if ports_up():
                return True
            time.sleep(0.1)
        return pid_alive(int(entry["pid"]))

    def _restart_running(self, rows: list[dict], labels: list[str]) -> list[str]:
        targets = [r for r in rows if r["label"] in labels and self._is_running(r["label"])]
        for r in targets:
            self.action_stop_one(r["label"])
        if not targets:
            return []
        # 配置只生成一次、整批共用日志时间戳再逐个拉起：每个实例都重新 materialize 的话，
        # 重写共享的 config.yml / message_ids.yml 会撞上前面刚启动进程的读取。
        self.ensure_materialized()
        log_root, stamp, child_env = qs.prepare_run()
        pids = {k: v for k, v in qs.load_pids(self.out).items()
                if pid_alive(int(v.get("pid") or 0))}
        for r in targets:
            entry = qs.spawn_instance(r, True, stamp, log_root, child_env)
            pids[r["label"]] = entry
            qs.save_pids(self.out, pids)
            log_line(f"start {r['label']} pid={entry['pid']}")
            if self.delay > 0:
                time.sleep(self.delay)
        return [r["label"] for r in targets]

    def action_add_instance(self, service: str, instance, group) -> dict:
        with self.lock:
            service = (service or "").strip()
            if service not in qs.SERVICES:
                raise qs.LayoutError(f"未知服务 {service!r}，可选: {', '.join(qs.START_ORDER)}")
            instances, groups, cfg = self._layout_model()
            used = instances.get(service, [])
            if instance in (None, ""):
                i = next((n for n in range(1, qs.MAX_INSTANCE_ID + 1) if n not in used), None)
                if i is None:
                    raise qs.LayoutError(f"{service} 的实例号已用满 1..{qs.MAX_INSTANCE_ID}")
            else:
                try:
                    i = int(instance)
                except (TypeError, ValueError):
                    raise qs.LayoutError("实例号必须是整数") from None
            if not 1 <= i <= qs.MAX_INSTANCE_ID:
                raise qs.LayoutError(f"实例号要在 1..{qs.MAX_INSTANCE_ID} 之间")
            if i in used:
                raise qs.LayoutError(f"{service}{i} 已经在当前布局里")

            new_instances = {k: list(v) for k, v in instances.items()}
            new_instances[service] = sorted(used + [i])
            new_groups = self._copy_groups(groups)
            gid = -1
            if qs.SERVICES[service]["grouped"]:
                if group in (None, ""):
                    if len(new_groups) != 1:
                        raise qs.LayoutError("当前有多个组，请指定要加入哪个组")
                    gid = next(iter(new_groups))
                else:
                    try:
                        gid = int(group)
                    except (TypeError, ValueError):
                        raise qs.LayoutError("所属组必须是整数") from None
                if gid not in new_groups:
                    have = ", ".join(str(x) for x in sorted(new_groups))
                    raise qs.LayoutError(f"没有 group {gid}（现有: {have}）")
                new_groups[gid][service] = sorted(new_groups[gid][service] + [i])

            label = f"{service}{i}"
            qs.validate(new_instances, new_groups, cfg)
            rows = qs.expand(new_instances, new_groups, cfg, self.out / "res", self.build_type)
            row = self._find(rows, label)
            qs.check_exes([row], self.build_type)

            # 先把新布局落盘并生成配置，再启动新实例；端口就绪后才重启需要新分组的进程。
            self._persist_layout(new_instances, new_groups)
            self.ensure_materialized()
            pids = {k: v for k, v in qs.load_pids(self.out).items()
                    if pid_alive(int(v.get("pid") or 0))}
            log_root, stamp, child_env = qs.prepare_run()
            entry = qs.spawn_instance(row, True, stamp, log_root, child_env)
            pids[label] = entry
            qs.save_pids(self.out, pids)
            log_line(f"add {label} pid={entry['pid']}")
            if not self._wait_listen(row, entry):
                raise qs.LayoutError(
                    f"已把 {label} 写进布局，但进程起来后很快退出（pid={entry['pid']}）；"
                    f"看日志排查：{entry.get('console') or entry.get('log') or ''}")
            # 新实例刚起来就是按新分组加载的，不在「受影响要重启」的名单里
            affected = [x for x in self._group_affected(groups, new_groups, rows) if x != label]
            restarted = self._restart_running(rows, affected)
            msg = f"已添加并启动 {label}（pid={entry['pid']}）"
            if restarted:
                msg += f"；已重启 {', '.join(restarted)} 以加载新分组"
            return {"ok": True, "message": msg, "label": label, "pid": entry["pid"],
                    "restarted": restarted}

    def action_remove_instance(self, label: str, remove_group: bool = False) -> dict:
        with self.lock:
            label = (label or "").strip()
            instances, groups, cfg = self._layout_model()
            rows = qs.expand(instances, groups, cfg, self.out / "res", self.build_type)
            row = self._find(rows, label)
            service, inst, gid = row["name"], row["instance"], row["group"]

            new_instances = {k: list(v) for k, v in instances.items()}
            new_groups = self._copy_groups(groups)
            removed_labels = [label]
            if qs.SERVICES[service]["grouped"]:
                if gid < 0:
                    raise qs.LayoutError(f"{label} 未归属任何组，布局本身有问题")
                remain = [x for x in new_groups[gid][service] if x != inst]
                if not remain:
                    if not remove_group:
                        raise qs.LayoutError(
                            f"group {gid} 里只剩 {label} 这一个 {service}，删掉后该组就无法工作；"
                            "可以点「连同组一起删除」移除整组，或到「分组」页签把它换成别的实例")
                    if len(groups) <= 1:
                        raise qs.LayoutError("不能删除最后一个分组，至少保留一个 group")
                    # 整组移除：该组所有成员实例一起从 instances / groups 中删掉
                    for key in qs.GROUP_KEYS:
                        for x in new_groups[gid].get(key, []):
                            new_instances[key] = [v for v in new_instances.get(key, []) if v != x]
                            removed_labels.append(f"{key}{x}")
                    new_groups.pop(gid)
                else:
                    new_groups[gid][service] = remain
            new_instances[service] = [x for x in new_instances[service] if x != inst]
            for k in list(new_instances):
                if not new_instances[k]:
                    new_instances.pop(k)
            qs.validate(new_instances, new_groups, cfg)

            removed = list(dict.fromkeys(removed_labels))
            stopped = []
            for lb in removed:
                res = self.action_stop_one(lb)
                if "pid=" in res.get("message", ""):
                    stopped.append(lb)
            self._persist_layout(new_instances, new_groups)
            self.ensure_materialized()
            rows_after = qs.expand(new_instances, new_groups, cfg, self.out / "res", self.build_type)
            restarted = self._restart_running(
                rows_after, self._group_affected(groups, new_groups, rows_after))
            msg = f"已从布局移除 {', '.join(removed)}"
            if stopped:
                msg += f"（已停止 {', '.join(stopped)}）"
            if restarted:
                msg += f"；已重启 {', '.join(restarted)} 以更新分组"
            log_line("remove " + ",".join(removed))
            return {"ok": True, "message": msg, "removed": removed, "restarted": restarted}

    # -- 分组编辑 -----------------------------------------------------------

    def _apply_groups(self, instances: dict[str, list[int]], old_groups: dict[int, dict],
                      new_groups: dict[int, dict], cfg: dict) -> dict:
        """校验并写回分组；只重启受影响且正在运行的实例。调用方要持锁。"""
        qs.validate(instances, new_groups, cfg)
        normalized_old = self._norm_groups(old_groups)
        normalized_new = self._norm_groups(new_groups)
        if normalized_old == normalized_new:
            return {"ok": True, "message": "分组没有变化", "changed": False, "restarted": []}
        rows_after = qs.expand(instances, normalized_new, cfg, self.out / "res", self.build_type)
        self._persist_layout(instances, normalized_new)
        self.ensure_materialized()
        restarted = self._restart_running(
            rows_after, self._group_affected(normalized_old, normalized_new, rows_after))
        msg = "已保存分组"
        if restarted:
            msg += f"；已重启 {', '.join(restarted)} 以加载新分组"
        log_line("save groups restart=" + ",".join(restarted))
        return {"ok": True, "message": msg, "changed": True, "restarted": restarted}

    def action_group_move(self, label: str, group) -> dict:
        with self.lock:
            label = (label or "").strip()
            instances, groups, cfg = self._layout_model()
            rows = qs.expand(instances, groups, cfg, self.out / "res", self.build_type)
            row = self._find(rows, label)
            service, inst, old_gid = row["name"], row["instance"], row["group"]
            if not qs.SERVICES[service]["grouped"]:
                raise qs.LayoutError(f"{label} 不参与分组（只有 {', '.join(qs.GROUP_KEYS)} 需要选组）")
            try:
                gid = int(group)
            except (TypeError, ValueError):
                raise qs.LayoutError("所属组必须是整数") from None
            if gid not in groups:
                have = ", ".join(str(x) for x in sorted(groups))
                raise qs.LayoutError(f"没有 group {gid}（现有: {have}）；要新建组请到「分组」页签")
            if gid == old_gid:
                return {"ok": True, "message": f"{label} 已经在组 {gid}", "changed": False, "restarted": []}
            new_groups = self._copy_groups(groups)
            new_groups[old_gid][service] = [x for x in new_groups[old_gid][service] if x != inst]
            new_groups[gid][service] = sorted(new_groups[gid][service] + [inst])
            try:
                res = self._apply_groups(instances, groups, new_groups, cfg)
            except qs.LayoutError as e:
                raise qs.LayoutError(f"无法把 {label} 移到组 {gid}：{e}") from None
            if res.get("changed"):
                res["message"] = f"已把 {label} 从组 {old_gid} 移到组 {gid}" + (
                    f"；已重启 {', '.join(res['restarted'])}" if res["restarted"] else "")
            return res

    def action_save_groups(self, raw_groups) -> dict:
        with self.lock:
            if not isinstance(raw_groups, list) or not raw_groups:
                raise qs.LayoutError("请求缺少 groups 列表")
            instances, old_groups, cfg = self._layout_model()
            allowed = {"id", "weight", *qs.GROUP_KEYS}
            new_groups: dict[int, dict] = {}
            for idx, item in enumerate(raw_groups):
                if not isinstance(item, dict):
                    raise qs.LayoutError(f"groups[{idx}] 必须是对象")
                extra = sorted(set(item) - allowed)
                if extra:
                    raise qs.LayoutError(f"groups[{idx}] 有不认识的字段: {', '.join(extra)}")
                try:
                    gid = int(item.get("id"))
                    weight = int(item.get("weight"))
                except (TypeError, ValueError):
                    raise qs.LayoutError(f"groups[{idx}] 的 id / weight 必须是整数") from None
                if gid < 1:
                    raise qs.LayoutError(f"组号必须 >= 1，实际 {gid}")
                if gid in new_groups:
                    raise qs.LayoutError(f"组号 {gid} 重复")
                if weight < 1:
                    raise qs.LayoutError(f"组 {gid} 的 weight 必须 >= 1")
                g = {"weight": weight}
                for key in qs.GROUP_KEYS:
                    vals = item.get(key, [])
                    if not isinstance(vals, list):
                        raise qs.LayoutError(f"组 {gid} 的 {key} 必须是实例号数组")
                    ids: list[int] = []
                    for v in vals:
                        if isinstance(v, bool):
                            raise qs.LayoutError(f"组 {gid} 的 {key} 含非法实例号 {v!r}")
                        try:
                            num = int(v)
                        except (TypeError, ValueError):
                            raise qs.LayoutError(f"组 {gid} 的 {key} 含非法实例号 {v!r}") from None
                        if num in ids:
                            raise qs.LayoutError(f"组 {gid} 的 {key} 里 {num} 重复")
                        ids.append(num)
                    g[key] = sorted(ids)
                new_groups[gid] = g
            try:
                return self._apply_groups(instances, old_groups, new_groups, cfg)
            except qs.LayoutError as e:
                raise qs.LayoutError(f"无法保存分组：{e}") from None

    def action_validate_text(self, text: str) -> dict:
        try:
            instances, groups, _, rows = self.parse_and_validate(text)
        except qs.LayoutError as e:
            return {"ok": False, "errors": str(e).split("\n"), "preview": []}
        return {
            "ok": True,
            "errors": [],
            "text": qs.layout_text(instances, groups),
            "preview": [{"label": r["label"], "group": r["group"], "ports": r["ports"]} for r in rows],
        }

    def action_save_profile(self, name: str, text: str) -> dict:
        name = (name or "").strip()
        if name == "default":
            raise qs.LayoutError("default 是脚本里的 LAYOUT，只读；请另取一个名字保存")
        if not PROFILE_RE.match(name):
            raise qs.LayoutError("配置名只能用字母、数字、下划线和短横线，长度 1-32，且以字母或数字开头")
        self.parse_and_validate(text)  # 不合格不落盘
        PROFILES_DIR.mkdir(parents=True, exist_ok=True)
        target = PROFILES_DIR / f"{name}.yml"
        tmp = target.with_suffix(".yml.tmp")
        tmp.write_text(text if text.endswith("\n") else text + "\n", encoding="utf-8")
        tmp.replace(target)
        log_line(f"save profile {name}")
        return {"ok": True, "message": f"已保存布局配置 {name}", "profiles": profile_names()}

    def action_apply_profile(self, profile: str) -> dict:
        with self.lock:
            if profile not in profile_names():
                raise qs.LayoutError(f"没有布局配置 {profile!r}")
            self.parse_and_validate(read_profile_text(profile))
            if self._alive_pids():
                raise BusyError("还有实例在运行，先全部停止再切换布局")
            self.active_profile = profile
            self._save_profile_state()
            log_line(f"switch profile {profile}")
            return {"ok": True, "message": f"已切换到布局配置 {profile}", "profile": profile}

    # -- POST 路由 ----------------------------------------------------------

    def handle_post(self, path: str, body: dict) -> dict:
        if path == "/api/start":
            return self.action_start_one(str(body.get("label", "")))
        if path == "/api/stop":
            return self.action_stop_one(str(body.get("label", "")))
        if path == "/api/restart":
            return self.action_restart_one(str(body.get("label", "")))
        if path == "/api/all/start":
            return self.action_start_all()
        if path == "/api/all/stop":
            return self.action_stop_all()
        if path == "/api/all/restart":
            return self.action_restart_all()
        if path == "/api/check":
            return self.action_check(bool(body.get("robot")))
        if path == "/api/open_log_dir":
            return self.action_open_log_dir(str(body.get("label", "")))
        if path == "/api/layout/validate":
            return self.action_validate_text(str(body.get("text", "")))
        if path == "/api/layout/save":
            return self.action_save_profile(str(body.get("name", "")), str(body.get("text", "")))
        if path == "/api/layout/apply":
            return self.action_apply_profile(str(body.get("profile", "")))
        if path == "/api/layout/add":
            return self.action_add_instance(str(body.get("service", "")), body.get("instance"),
                                            body.get("group"))
        if path == "/api/layout/remove":
            return self.action_remove_instance(str(body.get("label", "")),
                                               bool(body.get("remove_group")))
        if path == "/api/layout/group/move":
            return self.action_group_move(str(body.get("label", "")), body.get("group"))
        if path == "/api/layout/groups/save":
            return self.action_save_groups(body.get("groups"))
        raise qs.LayoutError(f"未知接口 {path}")


# ---------------------------------------------------------------------------
# HTTP 服务
# ---------------------------------------------------------------------------

PANEL: Panel  # main() 里初始化


class Handler(BaseHTTPRequestHandler):
    server_version = "gb-panel/1"
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):  # 静默访问日志，避免 pythonw 下刷屏
        return

    def _send(self, code: int, body: bytes, ctype: str) -> None:
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        try:
            self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError):
            pass

    def _json(self, code: int, obj: dict) -> None:
        self._send(code, json.dumps(obj, ensure_ascii=False).encode("utf-8"),
                   "application/json; charset=utf-8")

    def do_GET(self):  # noqa: N802
        u = urlparse(self.path)
        if u.path in ("/", "/index.html"):
            try:
                html = UI_INDEX.read_text(encoding="utf-8").replace("__PANEL_TOKEN__", PANEL.token)
            except OSError as e:
                return self._json(500, {"ok": False, "error": f"缺少前端页面 {UI_INDEX}: {e}"})
            return self._send(200, html.encode("utf-8"), "text/html; charset=utf-8")
        try:
            if u.path == "/api/health":
                return self._json(200, {"ok": True, "service": "gb-panel", "version": 1})
            if u.path == "/api/state":
                return self._json(200, PANEL.collect_state())
            if u.path == "/api/logs":
                q = parse_qs(u.query)
                get = lambda k, d="": (q.get(k) or [d])[0]
                try:
                    lines = int(get("lines", "300"))
                except ValueError:
                    lines = 300
                return self._json(200, PANEL.log_tail(get("label"), lines, get("level", "all"), get("q", "")))
            if u.path == "/api/layout":
                q = parse_qs(u.query)
                profile = (q.get("profile") or [None])[0]
                return self._json(200, PANEL.layout_info(profile))
            if u.path == "/api/check":
                return self._json(200, {"ok": True, "result": PANEL.last_check})
            return self._json(404, {"ok": False, "error": "not found"})
        except qs.LayoutError as e:
            return self._json(400, {"ok": False, "error": str(e)})
        except Exception as e:  # noqa: BLE001
            log_line("GET " + self.path + "\n" + traceback.format_exc())
            return self._json(500, {"ok": False, "error": f"{type(e).__name__}: {e}"})

    def do_POST(self):  # noqa: N802
        if self.headers.get("X-Panel-Token", "") != PANEL.token:
            return self._json(403, {"ok": False, "error": "缺少面板令牌，请刷新页面后重试"})
        u = urlparse(self.path)
        try:
            length = int(self.headers.get("Content-Length", "0") or "0")
            raw = self.rfile.read(min(length, 1 << 20)) if length > 0 else b"{}"
            body = json.loads(raw.decode("utf-8") or "{}")
            if not isinstance(body, dict):
                body = {}
        except (ValueError, UnicodeDecodeError):
            return self._json(400, {"ok": False, "error": "请求体不是合法 JSON"})

        if u.path == "/api/panel/quit":
            self._json(200, {"ok": True, "message": "面板已退出，服务进程继续运行"})
            threading.Thread(target=self.server.shutdown, daemon=True).start()
            return

        try:
            data = PANEL.handle_post(u.path, body)
            self._json(200, data)
        except qs.LayoutError as e:
            self._json(400, {"ok": False, "error": str(e)})
        except BusyError as e:
            self._json(409, {"ok": False, "error": str(e)})
        except Exception as e:  # noqa: BLE001
            log_line("POST " + self.path + "\n" + traceback.format_exc())
            self._json(500, {"ok": False, "error": f"{type(e).__name__}: {e}"})


# ---------------------------------------------------------------------------
# 启动 / 打开窗口
# ---------------------------------------------------------------------------

def open_window(url: str) -> None:
    if IS_WIN:
        cands = [shutil.which("msedge")]
        for base in (os.environ.get("ProgramFiles(x86)"), os.environ.get("ProgramFiles")):
            if base:
                cands.append(os.path.join(base, "Microsoft", "Edge", "Application", "msedge.exe"))
        for exe in cands:
            if exe and os.path.exists(exe):
                try:
                    subprocess.Popen([exe, f"--app={url}", "--window-size=1380,880"])
                    return
                except OSError:
                    pass
        try:
            os.startfile(url)  # type: ignore[attr-defined]
        except OSError:
            pass
        return
    if sys.platform == "darwin":
        subprocess.Popen(["open", url])
    else:
        subprocess.Popen(["xdg-open", url], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def panel_already_running(port: int) -> bool:
    try:
        with urllib.request.urlopen(f"http://127.0.0.1:{port}/api/health", timeout=1) as r:
            return json.loads(r.read().decode("utf-8")).get("service") == "gb-panel"
    except Exception:  # noqa: BLE001
        return False


def main() -> int:
    if sys.stdout is None:  # pythonw 启动时没有标准输出
        sys.stdout = open(os.devnull, "w", encoding="utf-8")
        sys.stderr = sys.stdout

    ap = argparse.ArgumentParser(description="gb_server 本地启服面板")
    ap.add_argument("--port", type=int, default=8899)
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("-t", "--build-type", default="Debug", choices=["Debug", "Release"])
    ap.add_argument("-o", "--out", default="tools/quickstart")
    ap.add_argument("-c", "--config", default="res/config/config.yml")
    ap.add_argument("-e", "--env", default="res/config/.env")
    ap.add_argument("--delay", type=float, default=0.3)
    ap.add_argument("--no-browser", action="store_true")
    args = ap.parse_args()

    url = f"http://127.0.0.1:{args.port}/"
    if panel_already_running(args.port):
        if not args.no_browser:
            open_window(url)
        return 0

    def resolve(p: str) -> Path:
        q = Path(p)
        return q if q.is_absolute() else (ROOT / q).resolve()

    global PANEL
    PANEL = Panel(args.host, args.port, resolve(args.out), args.build_type,
                  resolve(args.config), resolve(args.env), args.delay)
    try:
        server = ThreadingHTTPServer((args.host, args.port), Handler)
    except OSError as e:
        msg = f"无法监听 {args.host}:{args.port}（{e}）；换 --port 或关掉占用进程"
        log_line(msg)
        print("[ERROR] " + msg, file=sys.stderr)
        return 1
    server.daemon_threads = True

    if not args.no_browser:
        threading.Timer(0.3, lambda: open_window(url)).start()
    print(f"gb_server 启服台: {url}")
    print("关闭本窗口（或点页面右上角“退出面板”）只停面板，已启动的服务继续运行。")
    try:
        server.serve_forever(poll_interval=0.3)
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
