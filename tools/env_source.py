#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""env_source.py — .env 来源统一解析：本地路径 或 远端主机（ssh）。

工具脚本（quick_start / server_panel / gen_deploy / init_env）共用。支持两种远端写法：

  ssh://[user@]host[:port]/abs/path     例：ssh://fys@192.168.31.186/home/fys/workspace/gb_server/resource/config/.env
  [user@]host:/abs/path                 例：192.168.31.186:~/workspace/gb_server/resource/config/.env
  [user@]host:~/path

其它输入按本地路径处理（Windows 盘符 C:\\... / D:/... 不会被误判成远端）。
远端读写都走系统 ssh（沿用 ~/.ssh/config 里的 User / Port / 密钥；交互输密码时子进程继承当前终端，
面板等无终端场景请用密钥/ssh-agent 免密）。ssh 不可用、连不上、文件不存在都会抛出 EnvSourceError。
"""
from __future__ import annotations

import os
import re
import shlex
import subprocess
from dataclasses import dataclass
from pathlib import Path
from urllib.parse import unquote

# scp 风格：host 至少 2 个字符（排除 Windows 盘符），远端路径必须以 / 或 ~ 开头
_SCP_LIKE_RE = re.compile(
    r"^(?:(?P<user>[A-Za-z0-9._-]+)@)?(?P<host>[A-Za-z0-9._-]{2,}):(?P<path>(?:/|~).*)$")
_HOST_RE = re.compile(r"^[A-Za-z0-9._:-]+$")
_USER_RE = re.compile(r"^[A-Za-z0-9._-]+$")
_MISSING_RC = 44  # 远端脚本约定：文件不存在时用该退出码，便于和 ssh 连接错误区分


class EnvSourceError(RuntimeError):
    pass


@dataclass(frozen=True)
class RemoteEnv:
    """一个远端 .env 位置（host/user/port/path 都做过基本校验，可直接拼 ssh 命令）。"""

    host: str
    path: str
    user: str = ""
    port: int | None = None

    @property
    def target(self) -> str:
        return f"{self.user}@{self.host}" if self.user else self.host

    @property
    def display(self) -> str:
        port = f":{self.port}" if self.port else ""
        sep = "/" if self.path.startswith("~") else ""
        return f"ssh://{self.target}{port}{sep}{self.path}"


def _validate(host: str, user: str, spec: str) -> None:
    if not host or not _HOST_RE.match(host):
        raise EnvSourceError(f"远端 .env 主机名非法: {spec!r}")
    if user and not _USER_RE.match(user):
        raise EnvSourceError(f"远端 .env 用户名非法: {spec!r}")


def parse_remote_spec(spec: str) -> RemoteEnv | None:
    """识别远端写法并返回 RemoteEnv；本地路径（或已有同名本地文件）返回 None。"""
    s = (spec or "").strip()
    if not s:
        return None

    if s.lower().startswith("ssh://"):
        body = s[6:]
        authority, sep, rest = body.partition("/")
        if not sep or not rest or not authority:
            raise EnvSourceError(
                f"远端 .env 写法非法: {spec!r}（应为 ssh://[user@]host[:port]/abs/path）")
        user = ""
        if "@" in authority:
            user, authority = authority.rsplit("@", 1)
        host, port = authority, None
        if authority.startswith("["):  # IPv6：[::1]:22
            end = authority.find("]")
            if end < 0:
                raise EnvSourceError(f"远端 .env IPv6 地址缺 ']': {spec!r}")
            host = authority[1:end]
            tail = authority[end + 1:]
            if tail:
                if not tail.startswith(":") or not tail[1:].isdigit():
                    raise EnvSourceError(f"远端 .env 端口非法: {spec!r}")
                port = int(tail[1:])
        elif ":" in authority:
            host, _, port_s = authority.rpartition(":")
            if not port_s.isdigit():
                raise EnvSourceError(f"远端 .env 端口非法: {spec!r}")
            port = int(port_s)
        _validate(host, user, spec)
        if port is not None and not (1 <= port <= 65535):
            raise EnvSourceError(f"远端 .env 端口超出范围: {spec!r}")
        return RemoteEnv(host=host, path=unquote("/" + rest), user=user, port=port)

    # 本地已有同名文件时优先当本地路径
    try:
        if Path(s).expanduser().is_file():
            return None
    except OSError:
        pass

    m = _SCP_LIKE_RE.match(s)
    if not m:
        return None
    user = m.group("user") or ""
    host = m.group("host")
    _validate(host, user, spec)
    return RemoteEnv(host=host, path=m.group("path"), user=user)


def is_remote_spec(spec: str) -> bool:
    return parse_remote_spec(spec) is not None


def _decode(data: bytes) -> str:
    return data.decode("utf-8", errors="replace")


def _path_expr(path: str) -> str:
    """远端 shell 里的路径表达式：~ / ~/x 展开 $HOME，其余必须绝对路径。"""
    if path == "~":
        return '"$HOME"'
    if path.startswith("~/"):
        return '"$HOME"/' + shlex.quote(path[2:])
    if not path.startswith("/"):
        raise EnvSourceError(f"远端 .env 路径必须是绝对路径或以 ~/ 开头: {path!r}")
    return shlex.quote(path)


def _run_ssh(env: RemoteEnv, remote_cmd: str, *, stdin_bytes: bytes | None = None
             ) -> subprocess.CompletedProcess[bytes]:
    cmd = ["ssh", "-o", "ConnectTimeout=10", "-o", "ServerAliveInterval=15"]
    if env.port:
        cmd += ["-p", str(env.port)]
    cmd += [env.target, remote_cmd]
    try:
        # stdin=None 时继承当前终端，ssh 需要密码/确认 host key 时可以正常交互
        return subprocess.run(cmd, input=stdin_bytes, capture_output=True)
    except FileNotFoundError:
        raise EnvSourceError(
            "找不到 ssh 命令；读写远端 .env 需要安装 OpenSSH 客户端（Windows 10+ 自带）") from None
    except OSError as e:
        raise EnvSourceError(f"执行 ssh 失败: {e}") from None


def _read_remote(env: RemoteEnv, *, missing_ok: bool) -> str | None:
    q = _path_expr(env.path)
    cmd = f"if [ -f {q} ]; then cat -- {q}; else exit {_MISSING_RC}; fi"
    proc = _run_ssh(env, cmd)
    if proc.returncode == _MISSING_RC:
        if missing_ok:
            return None
        raise EnvSourceError(f"远端 .env 不存在: {env.display}")
    if proc.returncode != 0:
        err = _decode(proc.stderr).strip() or f"ssh 退出码 {proc.returncode}"
        raise EnvSourceError(f"读取远端 .env 失败: {env.display}: {err}")
    return _decode(proc.stdout)


def read_env_text(spec: str, *, missing_ok: bool = False) -> tuple[str | None, str]:
    """读取 .env 文本，返回 (内容, 来源描述)；missing_ok=True 时本地/远端不存在返回 None。"""
    env = parse_remote_spec(spec)
    if env is not None:
        return _read_remote(env, missing_ok=missing_ok), env.display
    path = Path(spec).expanduser()
    if not path.is_file():
        if missing_ok:
            return None, str(path)
        raise EnvSourceError(f"找不到 .env: {path}")
    return path.read_text(encoding="utf-8"), str(path)


def write_remote(env: RemoteEnv, text: str, *, mode: int = 0o600) -> str:
    """把文本原子写到远端路径（临时文件 + mv，目录不存在自动创建）。"""
    q = _path_expr(env.path)
    # $HOME 里带引号，dirname/mktemp 用 "$d" 统一承载，避免路径空格/特殊字符问题
    cmd = (
        "set -e; "
        "umask 077; "
        f'd=$(dirname -- {q}); mkdir -p -- "$d"; '
        'tmp=$(mktemp "$d"/.gb_env.XXXXXX); '
        'trap \'rm -f -- "$tmp"\' EXIT; '
        'cat > "$tmp"; '
        f'mv -f -- "$tmp" {q}; '
        f'chmod {mode:o} -- {q}'
    )
    proc = _run_ssh(env, cmd, stdin_bytes=text.encode("utf-8"))
    if proc.returncode != 0:
        err = _decode(proc.stderr).strip() or f"ssh 退出码 {proc.returncode}"
        raise EnvSourceError(f"写入远端 .env 失败: {env.display}: {err}")
    return env.display


def write_env_text(spec: str, text: str, *, mode: int = 0o600) -> str:
    """写入 .env（本地原子替换；远端走 ssh 原子替换）。返回目标描述。"""
    env = parse_remote_spec(spec)
    if env is not None:
        return write_remote(env, text, mode=mode)
    path = Path(spec).expanduser()
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_name(f"{path.name}.{os.getpid()}.tmp")
    tmp.write_text(text, encoding="utf-8", newline="\n")
    try:
        os.chmod(tmp, mode)
    except OSError:
        pass
    os.replace(tmp, path)
    return str(path)


def resolve_local(spec: str, cache_dir: Path, *, cache_name: str = ".env.remote"
                  ) -> tuple[Path, str]:
    """把 .env 来源落成本地可读文件。

    本地路径原样返回（不检查存在，沿用调用方的 .env.example 回退逻辑）；
    远端则拉取内容写到 `cache_dir/cache_name` 并返回该缓存路径 + 远端来源描述。
    """
    env = parse_remote_spec(spec)
    if env is None:
        path = Path(spec).expanduser()
        return path, str(path)
    text, label = read_env_text(spec)
    assert text is not None
    cache_dir.mkdir(parents=True, exist_ok=True)
    cache = cache_dir / cache_name
    tmp = cache.with_name(f"{cache.name}.{os.getpid()}.tmp")
    tmp.write_text(text, encoding="utf-8", newline="\n")
    os.replace(tmp, cache)
    return cache, label
