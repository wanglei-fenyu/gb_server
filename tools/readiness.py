"""Passive owner-aware readiness for locally launched services.

Never probes by connecting when the OS exposes listening sockets.  A listener
that belongs to another process is busy, not ready, and is never stopped here.
"""
from __future__ import annotations

from dataclasses import dataclass
from enum import Enum
import ipaddress
import os
from pathlib import Path
import socket
import time


class State(str, Enum):
    READY = "ready"
    STARTING = "starting"
    EXITED = "exited"
    BUSY = "busy"
    STOPPED = "stopped"
    UNKNOWN = "unknown"


@dataclass(frozen=True)
class Result:
    label: str
    state: State
    reason: str = ""
    pid: int = 0
    port: int = 0
    owner_pid: int | None = None

    @property
    def ready(self) -> bool:
        return self.state is State.READY

    def describe(self) -> str:
        where = f":{self.port}" if self.port else ""
        owner = f", owner={self.owner_pid}" if self.owner_pid else ""
        return f"{self.state.value}{where}{owner}" + (f": {self.reason}" if self.reason else "")


def wildcard(addr: str) -> bool:
    try:
        return ipaddress.ip_address(addr.partition("%")[0]).is_unspecified
    except ValueError:
        return False


def covers_listener(addr: str, wanted: str) -> bool:
    """A concrete advertised address also reaches its loopback / wildcard."""
    if wanted in ("", "0.0.0.0", "::", "127.0.0.1", "::1", "localhost"):
        return True
    try:
        return (wildcard(addr) or ipaddress.ip_address(addr).is_loopback
                or ipaddress.ip_address(addr) == ipaddress.ip_address(wanted)
                or (ipaddress.ip_address(addr).ipv4_mapped == ipaddress.ip_address(wanted)
                    if isinstance(ipaddress.ip_address(addr), ipaddress.IPv6Address)
                    and isinstance(ipaddress.ip_address(wanted), ipaddress.IPv4Address) else False))
    except ValueError:
        return False


def _win_listeners() -> dict[tuple[int, str, int], int] | None:
    try:
        from quick_start import _iphlpapi, _AF_INET, _AF_INET6, _TCP_TABLE_OWNER_PID_LISTENER
        from quick_start import _MIB_TCPROW_OWNER_PID, _MIB_TCP6ROW_OWNER_PID, _ERROR_INSUFFICIENT_BUFFER
        import ctypes
        from ctypes import wintypes
    except (AttributeError, ImportError, OSError):
        return None
    _iphlpapi.GetExtendedTcpTable.argtypes = [
        ctypes.c_void_p, ctypes.POINTER(wintypes.DWORD), wintypes.BOOL,
        wintypes.ULONG, ctypes.c_int, wintypes.ULONG,
    ]
    _iphlpapi.GetExtendedTcpTable.restype = wintypes.DWORD
    out: dict[tuple[int, str, int], int] = {}
    got = False
    for family, rowtype in ((_AF_INET, _MIB_TCPROW_OWNER_PID), (_AF_INET6, _MIB_TCP6ROW_OWNER_PID)):
        size = wintypes.DWORD(0)
        status = _iphlpapi.GetExtendedTcpTable(None, ctypes.byref(size), False, family,
                                              _TCP_TABLE_OWNER_PID_LISTENER, 0)
        if status != _ERROR_INSUFFICIENT_BUFFER or size.value <= ctypes.sizeof(wintypes.DWORD):
            continue
        buf = ctypes.create_string_buffer(size.value)
        if _iphlpapi.GetExtendedTcpTable(buf, ctypes.byref(size), False, family,
                                         _TCP_TABLE_OWNER_PID_LISTENER, 0) != 0:
            continue
        got = True
        raw = buf.raw
        count = int.from_bytes(raw[:4], "little")
        size_of_row = ctypes.sizeof(rowtype)
        if count > (len(raw) - 4) // size_of_row:
            return None
        for i in range(count):
            row = rowtype.from_buffer_copy(raw[4 + i * size_of_row:4 + (i + 1) * size_of_row])
            port = socket.ntohs(int(row.dwLocalPort) & 0xFFFF)
            addr = socket.inet_ntop(socket.AF_INET, int(row.dwLocalAddr).to_bytes(4, "little")) if family == _AF_INET else socket.inet_ntop(socket.AF_INET6, bytes(row.ucLocalAddr))
            out[(socket.AF_INET if family == _AF_INET else socket.AF_INET6, addr, port)] = int(row.dwOwningPid)
    return out if got else None


def _linux_listeners() -> dict[tuple[int, str, int], int | None] | None:
    """Inodes identify listeners even when they were inherited by a worker."""
    fd_candidates: dict[str, list[Path]] = {}
    inodes = set()
    got = False
    for name in ("tcp", "tcp6"):
        try:
            lines = (Path("/proc/net") / name).read_text(encoding="ascii").splitlines()[1:]
        except OSError:
            continue
        got = True
        for line in lines:
            parts = line.split()
            if len(parts) < 10 or parts[3] != "0A":
                continue
            try:
                raw, port = parts[1].split(":")
                if len(raw) == 8:
                    addr = socket.inet_ntop(socket.AF_INET, int(raw, 16).to_bytes(4, "little"))
                else:
                    b = bytes.fromhex(raw)
                    addr = socket.inet_ntop(socket.AF_INET6, b"".join(b[i:i+4][::-1] for i in range(0, 16, 4)))
                inode = int(parts[9])
            except ValueError:
                continue
            inodes.add(inode)
            fd_candidates[str(inode)] = []
    if not got:
        return None
    # Only resolve inodes with listeners; do not read every open FD in every process.
    proc = Path("/proc")
    try:
        processes = [p / "fd" for p in proc.iterdir() if p.name.isdigit()]
    except OSError:
        processes = []
    targets = {f"socket:[{inode}]": fd_candidates[str(inode)] for inode in inodes}
    for fd_dir in processes:
        try:
            entries = list(fd_dir.iterdir())
        except OSError:
            continue
        for fd in entries:
            try:
                target = os.readlink(fd)
            except OSError:
                continue
            if target in targets:
                targets[target].append(fd)
    out = {}
    for name in ("tcp", "tcp6"):
        try:
            lines = (Path("/proc/net") / name).read_text(encoding="ascii").splitlines()[1:]
        except OSError:
            continue
        for line in lines:
            parts = line.split()
            if len(parts) < 10 or parts[3] != "0A":
                continue
            try:
                raw, port = parts[1].split(":")
                if len(raw) == 8:
                    addr = socket.inet_ntop(socket.AF_INET, int(raw, 16).to_bytes(4, "little"))
                else:
                    b = bytes.fromhex(raw)
                    addr = socket.inet_ntop(socket.AF_INET6, b"".join(b[i:i+4][::-1] for i in range(0, 16, 4)))
                key = (socket.AF_INET if name == "tcp" else socket.AF_INET6, addr, int(port, 16))
                holders = fd_candidates.get(str(int(parts[9])), [])
                # fd 形如 /proc/<pid>/fd/<n>：pid 在 fd.parent.parent.name（fd.parent 是 ".../fd"）。
                out[key] = next(
                    (int(fd.parent.parent.name) for fd in holders
                     if fd.name.isdigit() and str(fd.parent.parent.name).isdigit()),
                    None)
            except ValueError:
                continue
    return out


def listener_table() -> dict[tuple[int, str, int], int | None] | None:
    """(socket family, bound IP, port) -> owning PID (None when the OS cannot reveal it)."""
    return _win_listeners() if os.name == "nt" else _linux_listeners() if Path("/proc/net/tcp").exists() else None


def probe(port: int, host: str = "127.0.0.1", timeout: float = 0.15) -> bool:
    """OPT-IN helper for platforms without a passive socket table, never a readiness default."""
    try:
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
            s.settimeout(timeout)
            return s.connect_ex((host, int(port))) == 0
    except OSError:
        return False


def _alive(pid: int) -> bool:
    import quick_start as qs
    return qs.pid_alive(pid)


def check(rows: list[dict], entries: dict[str, dict], adv: str = "", *,
          table: object = ..., alive: object = _alive, identity: object = None) -> list[Result]:
    """Classify exact listeners owned by the recorded process.

    table sentinel keeps a single OS table snapshot per poll.  The last timeout
    poll is final: an instance that just became ready is not reported as failed.
    """
    if table is ...:
        table = listener_table()  # None means authoritative table unavailable.
    cache: dict[int, bool] = {}
    results = []
    for row in rows:
        label = row["label"]
        entry = entries.get(label)
        pid = int(entry.get("pid") or 0) if isinstance(entry, dict) else 0
        if not pid:
            results.append(Result(label, State.STOPPED, "未启动或进程记录损坏"))
            continue
        def is_alive() -> bool:
            if pid not in cache:
                cache[pid] = bool(alive(pid))
            return cache[pid]
        if not is_alive():
            results.append(Result(label, State.EXITED, "进程已退出", pid))
            continue
        if identity is not None and not identity(entry):
            results.append(Result(label, State.EXITED, "pid 已属于其它进程", pid))
            continue
        bad, unknown = [], []
        for kind, port in row["ports"].items():
            if kind.lower() in {"kcp", "udp"}:
                continue  # readiness does not conflate a UDP endpoint with a TCP listener
            if table is None:
                unknown.append(port)
                continue
            holders = [owner for (family, addr, found), owner in table.items()
                       if found == port and covers_listener(addr, adv)]
            if pid in holders:
                continue
            foreign = next((owner for owner in holders if owner not in (None, pid)), None)
            bad.append(Result(label, State.BUSY if foreign else State.UNKNOWN,
                              "端口被其它进程监听" if foreign else "监听端口无法核实归属",
                              pid, port, foreign))
        if not bad and not unknown:
            results.append(Result(label, State.READY, pid=pid, port=next(iter(row["ports"]), 0)))
        elif bad:
            results.append(bad[0])
        elif table is None:
            # Readiness needs proof of ownership, not an optimistic connect.  Give an
            # explicit warning; server_panel/CLI must surface this confusion.
            results.append(Result(label, State.UNKNOWN, "系统监听表不可用，无法核实端口归属", pid, unknown[0]))
        else:
            results.append(Result(label, State.STARTING, "尚未开始监听", pid))
    return results


def wait(rows: list[dict], entries: dict[str, dict], timeout: float = 10.0, adv: str = "",
         *, on_ready=None, on_exit=None, poll: float = 0.15,
         table_fn=lambda: listener_table(), **kwargs) -> list[Result]:
    """Wait until every process is ready/immutable failure, open, or timeout."""
    pending = {r["label"]: r for r in rows if r["label"] in entries}
    final: dict[str, Result] = {}
    deadline = time.monotonic() + max(0.0, timeout)
    while pending:
        table = table_fn()
        for result in check(list(pending.values()), entries, adv, table=table, **kwargs):
            if result.ready:
                pending.pop(result.label, None)
                final[result.label] = result
                if on_ready:
                    on_ready(result)
            elif result.state in (State.EXITED, State.BUSY, State.UNKNOWN, State.STOPPED):
                pending.pop(result.label, None)
                final[result.label] = result
                if on_exit:
                    on_exit(result)
        if not pending or time.monotonic() >= deadline:
            break
        time.sleep(poll)
    for result in check(list(pending.values()), entries, adv, **kwargs):  # final poll wins at timeout
        final[result.label] = result
        if on_ready and result.ready:
            on_ready(result)
        if not result.ready and on_exit:
            on_exit(result)
    return [final[r["label"]] for r in rows if r["label"] in final]


def live_entries(entries: dict[str, dict], *, alive: object = _alive, identity: object = None) -> dict[str, dict]:
    return {label: entry for label, entry in entries.items()
            if isinstance(entry, dict) and int(entry.get("pid") or 0) > 0
            and alive(int(entry["pid"])) and (identity is None or identity(entry))}


def ensure(rows: list[dict], entries: dict[str, dict], out: Path, spawn, save, *,
           timeout: float = 10.0, retries: int = 2, adv: str = "", on_retry=None,
           stop: object = None, **kwargs) -> list[Result]:
    """Bounded recovery of owned, dead/unready processes; busy ports never retry."""
    by_label = {r["label"]: r for r in rows}
    tracked = [r for r in rows if r["label"] in entries]
    # 全程保留每个实例的最新判定：不能因为某次只重试了部分实例而丢掉 BUSY/UNKNOWN
    # 等“不再重试”的结果（否则调用方会把它们误报为已就绪）。
    results = {r.label: r for r in wait(tracked, entries, timeout, adv, **kwargs)}
    for attempt in range(retries):
        failed = {label: r for label, r in results.items()
                  if r.state in (State.EXITED, State.STARTING)}
        if not failed:
            break
        retried: list[str] = []
        for label, failure in failed.items():
            old = entries[label]
            owned = failure.state == State.EXITED or (stop is not None and stop(old))
            if not owned:
                continue  # do not kill a foreign/reused PID, or retry a busy-port listener
            fresh = spawn(by_label[label])
            entries[label] = fresh
            save(entries)  # persist immediately; Ctrl+C after spawn must leave a recoverable PID
            retried.append(label)
            if on_retry:
                on_retry(label, fresh, attempt + 1, failure.reason)
        if not retried:
            break
        after = wait([by_label[label] for label in retried],
                     {label: entries[label] for label in retried}, timeout, adv, **kwargs)
        for r in after:
            results[r.label] = r
    return [results[r["label"]] for r in rows if r["label"] in results]
