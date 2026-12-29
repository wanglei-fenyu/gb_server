#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""init_env.py — 从 resource/config/.env.example 生成/补全 resource/config/.env。

幂等：已有 resource/config/.env 时保留已填值，只补缺失项并清理模板遗留项：
  1. 补 GB_ADVERTISE_IP（优先 --host-ip > 已有有效值 > 自动探测本机出口 IP），
     以及 GB_BIND_IP / 中间件 host、port、URL / GB_INSTANCE_ID 等缺失默认值；
     共享开发中间件（NATS / etcd / PostgreSQL / Redis / MongoDB）默认指向 192.168.31.186；
  2. 移除 SVC_NAME / SVC_NATS_QUEUE（Go 服务按服务类型自动推导服务名与队列组，
     在共用 .env 里写死会让 login/mail/chat 串用同一个名字）；
  3. GB_ADMIN_TOKEN 缺失、短于 16 字符或仍是 gb-admin-smoke-token* 占位时
     自动生成随机 token（--force-token 可强制重新生成）；
  4. 同步写 deploy/prometheus/secrets/admin_token（与 .env 的 token 完全一致、无换行）。

用法：
  python tools/init_env.py --host-ip 192.168.31.186
  python tools/init_env.py --force-token
  python tools/init_env.py --env resource/config/.env --example resource/config/.env.example
  # 直接补全远端主机上的 .env（经 ssh 读、合并、原子写回；Prometheus token 也写到远端对应路径）
  python tools/init_env.py --env 192.168.31.186:~/workspace/gb_server/resource/config/.env
"""
from __future__ import annotations

import argparse
import os
import re
import secrets
import socket
import sys
from pathlib import Path

from env_source import (EnvSourceError, RemoteEnv, parse_remote_spec, read_env_text,
                        write_env_text, write_remote)

ROOT = Path(__file__).resolve().parent.parent
KEY_RE = re.compile(r"^\s*#?\s*([A-Za-z_][A-Za-z0-9_]*)=")
# 共享开发中间件（NATS / etcd / PostgreSQL / Redis / MongoDB）统一部署在这台机器上；
# Windows 与 Linux 通过 GB_CLUSTER 区分命名空间，共用同一套基础设施。
SHARED_MW_HOST = "192.168.31.186"


def parse_env(text: str) -> dict[str, str]:
    values: dict[str, str] = {}
    for line in text.splitlines():
        s = line.strip()
        if not s or s.startswith("#") or "=" not in s:
            continue
        key, _, val = s.partition("=")
        key = key.strip()
        if key:
            values[key] = val.strip()
    return values


def template_order(text: str) -> list[str]:
    order: list[str] = []
    for line in text.splitlines():
        m = KEY_RE.match(line)
        if m and m.group(1) not in order:
            order.append(m.group(1))
    return order


def detect_lan_ip() -> str:
    """探测本机对外可达 IP（UDP connect 不实际发包），失败回退主机名解析。"""
    try:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        try:
            s.connect(("8.8.8.8", 80))
            ip = s.getsockname()[0]
        finally:
            s.close()
        if ip and not ip.startswith("127."):
            return ip
    except OSError:
        pass
    try:
        ip = socket.gethostbyname(socket.gethostname())
        if ip and not ip.startswith("127."):
            return ip
    except OSError:
        pass
    return "127.0.0.1"


def remote_prometheus_token_env(remote: RemoteEnv) -> RemoteEnv | None:
    """远端 .env 位于 <root>/resource/config/.env 时，推导同根目录下的 Prometheus token 路径。"""
    suffix = "/resource/config/.env"
    if not remote.path.endswith(suffix):
        return None
    root = remote.path[:-len(suffix)]
    return RemoteEnv(host=remote.host, user=remote.user, port=remote.port,
                     path=root + "/deploy/prometheus/secrets/admin_token")


def main() -> int:
    ap = argparse.ArgumentParser(description="生成/补全 resource/config/.env 并同步 Prometheus token")
    ap.add_argument("--env", default=str(ROOT / "resource" / "config" / ".env"),
                    help="目标 .env（默认 resource/config/.env；支持远端 host:/path 或 "
                         "ssh://user@host[:port]/path，经 ssh 读写）")
    ap.add_argument("--example", default=str(ROOT / "resource" / "config" / ".env.example"),
                    help="模板路径（默认 resource/config/.env.example）")
    ap.add_argument("--host-ip", default="", help="对外宣告 IP（写入 GB_ADVERTISE_IP，并作为各中间件默认 host）")
    ap.add_argument("--force-token", action="store_true", help="强制重新生成 GB_ADMIN_TOKEN")
    ap.add_argument("--skip-prometheus-token", action="store_true",
                    help="不写 deploy/prometheus/secrets/admin_token")
    ap.add_argument("--prometheus-token-file",
                    default=str(ROOT / "deploy" / "prometheus" / "secrets" / "admin_token"),
                    help="Prometheus token 文件路径")
    args = ap.parse_args()

    example_path = Path(args.example).expanduser().resolve()
    if not example_path.is_file():
        print(f"ERROR: 模板不存在: {example_path}", file=sys.stderr)
        return 1

    try:
        remote_env = parse_remote_spec(args.env)
        env_path = Path(args.env).expanduser().resolve() if remote_env is None else None
        existing_text, existing_label = read_env_text(args.env, missing_ok=True)
    except EnvSourceError as e:
        print(f"ERROR: {e}", file=sys.stderr)
        return 1
    env_label = str(env_path) if env_path is not None else existing_label

    template_text = example_path.read_text(encoding="utf-8")
    if existing_text is not None:
        values = parse_env(existing_text)
        source = "existing .env"
    else:
        values = parse_env(template_text)
        source = ".env.example"

    cur_adv = (values.get("GB_ADVERTISE_IP") or "").strip()
    changed: list[str] = []
    if args.host_ip.strip():
        host_ip = args.host_ip.strip()
        if cur_adv != host_ip:
            values["GB_ADVERTISE_IP"] = host_ip
            if "GB_ADVERTISE_IP" not in changed:
                changed.append("GB_ADVERTISE_IP")
    elif cur_adv and cur_adv != "0.0.0.0":
        host_ip = cur_adv
    else:
        host_ip = detect_lan_ip()
        values["GB_ADVERTISE_IP"] = host_ip
        changed.append("GB_ADVERTISE_IP")

    if values.get("GB_ADVERTISE_IP", "").strip() == "0.0.0.0":
        values["GB_ADVERTISE_IP"] = host_ip
        if "GB_ADVERTISE_IP" not in changed:
            changed.append("GB_ADVERTISE_IP")

    # 集群标识：Windows 与 Linux 共用同一套中间件时各用各的命名空间
    default_cluster = "win_dev" if os.name == "nt" else "linux_dev"
    defaults = {
        "GB_CLUSTER": default_cluster,
        "GB_BIND_IP": "0.0.0.0",
        "GB_PG_HOST": SHARED_MW_HOST,
        "GB_PG_PORT": "5432",
        "GB_PG_USER": "fys",
        "GB_PG_PASSWORD": "fengyu",
        "GB_PG_DATABASE": "postgres",
        "GB_PG_POOL_SIZE": "1",
        "GB_REDIS_HOST": SHARED_MW_HOST,
        "GB_REDIS_PORT": "6379",
        "GB_REDIS_PASSWORD": "fengyu",
        "GB_MONGO_HOST": SHARED_MW_HOST,
        "GB_MONGO_PORT": "27017",
        "GB_MONGO_USER": "fys",
        "GB_MONGO_PASSWORD": "fengyu",
        "GB_MONGO_AUTH_SOURCE": "admin",
        "GB_NATS_URL": f"nats://{SHARED_MW_HOST}:4222",
        "GB_ETCD_URL": f"http://{SHARED_MW_HOST}:2379",
        "GB_INSTANCE_ID": "1",
        "SVC_REQUEST_TIMEOUT": "2s",
        "SVC_SHUTDOWN_TIMEOUT": "10s",
        "SVC_LOG_LEVEL": "info",
    }
    for key, val in defaults.items():
        if key not in values:
            values[key] = val  # 缺失键补全（空串默认值也会落一行占位）
            changed.append(key)
        elif val and not (values.get(key) or "").strip():
            values[key] = val  # 已有键但为空，且默认值非空时补默认值
            changed.append(key)

    token = (values.get("GB_ADMIN_TOKEN") or "").strip()
    if args.force_token or len(token) < 16 or token.startswith("gb-admin-smoke-token"):
        token = secrets.token_hex(24)
        values["GB_ADMIN_TOKEN"] = token
        changed.append("GB_ADMIN_TOKEN" if args.force_token else "GB_ADMIN_TOKEN(随机生成)")

    # 模板遗留：共用 .env 里写死服务名/队列组会让 Go 的 login/mail/chat 串名，交由各服务默认推导；
    # GB_PG_SCHEMA 已废弃（PG schema 统一取 GB_CLUSTER）
    removed: list[str] = []
    for key in ("SVC_NAME", "SVC_NATS_QUEUE", "GB_PG_SCHEMA"):
        if key in values:
            values.pop(key)
            removed.append(key)

    order = template_order(template_text)
    keys = [k for k in order if k in values] + [k for k in values if k not in order]

    lines = [
        "# 由 tools/init_env.* 生成/补全；仅本机使用，.gitignore 已忽略，禁止提交到仓库",
        "# GB_ADVERTISE_IP 必须是本机真实可达 IP；GB_ADMIN_TOKEN 需与 Prometheus admin_token 一致",
    ]
    lines += [f"{k}={values[k]}" for k in keys]
    try:
        write_env_text(args.env, "\n".join(lines) + "\n")
    except EnvSourceError as e:
        print(f"ERROR: {e}", file=sys.stderr)
        return 1

    if not args.skip_prometheus_token:
        if remote_env is not None:
            token_env = remote_prometheus_token_env(remote_env)
            if token_env is None:
                print("WARN: 远端 .env 路径不是 <根>/resource/config/.env，跳过远端 Prometheus token 同步；"
                      "可加 --skip-prometheus-token 跳过该步骤后自行同步", file=sys.stderr)
            else:
                try:
                    write_remote(token_env, token, mode=0o644)
                except EnvSourceError as e:
                    print(f"ERROR: {e}", file=sys.stderr)
                    return 1
                print(f"prometheus token: {token_env.display}")
        else:
            tok_path = Path(args.prometheus_token_file).expanduser().resolve()
            tok_path.parent.mkdir(parents=True, exist_ok=True)
            tok_path.write_text(token, encoding="utf-8", newline="")
            try:
                os.chmod(tok_path, 0o644)  # 644：Prometheus 容器以 nobody 运行，600 会 permission denied
            except OSError:
                pass
            print(f"prometheus token: {tok_path}")

    warnings: list[str] = []
    for key in ("GB_PG_PASSWORD", "GB_REDIS_PASSWORD"):
        if not (values.get(key) or "").strip():
            warnings.append(key)
    if (values.get("GB_MONGO_HOST") or "").strip() and not (values.get("GB_MONGO_PASSWORD") or "").strip():
        warnings.append("GB_MONGO_PASSWORD")

    print(f"env    : {env_label} (source: {source})")
    print(f"host_ip: {host_ip}")
    print("changed:", ", ".join(changed) if changed else "无（已完整）")
    if removed:
        print("removed:", ", ".join(removed))
    for key in warnings:
        print(f"WARN: {key} 为空，请手动填入实际口令后再启动服务", file=sys.stderr)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
