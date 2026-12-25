#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""check_health.py — gb_server 运维巡检：一次性核对所有进程的 admin 端点。

检查项（每个实例端口）：
  免鉴权  GET /healthz  存活           -> 200 且 status=ok
  免鉴权  GET /livez    存活           -> 200
  免鉴权  GET /readyz   就绪           -> 200 且 status=ready（503 记为未就绪）
  Bearer  GET /metrics  Prometheus     -> 200 且包含 gb_uptime_seconds
  Bearer  GET /version  构建信息       -> 200

token 取值顺序：--token > --token-file > 环境变量 GB_ADMIN_TOKEN >
                deploy/prometheus/secrets/admin_token > res/config/.env 的 GB_ADMIN_TOKEN
没有 token 时跳过两个 Bearer 项并给出 WARN（不算失败）。

用法：
  python tools/check_health.py
  python tools/check_health.py --ports 20091,20092,20093,20094 --token-file deploy/prometheus/secrets/admin_token
  python tools/check_health.py --ports 20091,20092,20093,20094,20095 --json
  python tools/check_health.py --host 127.0.0.1 --timeout 2

退出码：0 = 全部通过（允许 WARN）；1 = 至少一项 FAIL；2 = 参数/使用错误。
适合放进 cron / systemd timer / CI 冒烟 / 发布后验收。
"""
from __future__ import annotations

import argparse
import json
import os
import sys
import urllib.error
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_PORTS = [20091, 20092, 20093, 20094]
APP_NAMES = {20091: "login", 20092: "gateway", 20093: "space", 20094: "dbmgr"}


def parse_env_value(path: Path, key: str) -> str:
    try:
        for raw in path.read_text(encoding="utf-8", errors="ignore").splitlines():
            line = raw.strip()
            if not line or line.startswith("#") or "=" not in line:
                continue
            if line.startswith("export "):
                line = line[7:].strip()
            k, v = line.split("=", 1)
            if k.strip() != key:
                continue
            v = v.strip()
            if v and v[0] in ('"', "'"):
                end = v.find(v[0], 1)
                if end >= 0:
                    v = v[1:end]
            elif " #" in v:
                v = v.split(" #", 1)[0].strip()
            return v
    except OSError:
        pass
    return ""


def find_token(explicit: str, token_file: str) -> tuple[str, str]:
    if explicit:
        return explicit, "--token"
    candidates = ([Path(token_file)] if token_file else []) + [
        ROOT / "deploy/prometheus/secrets/admin_token",
        Path("/etc/prometheus/secrets/admin_token"),
        ROOT / "res/config/.env",
    ]
    for p in candidates:
        if not p.is_file():
            continue
        if p.name == "admin_token":
            val = p.read_text(encoding="utf-8", errors="ignore").strip()
            if val:
                return val, str(p)
        else:
            val = parse_env_value(p, "GB_ADMIN_TOKEN")
            if val:
                return val, f"{p}:GB_ADMIN_TOKEN"
    env = os.environ.get("GB_ADMIN_TOKEN", "").strip()
    if env:
        return env, "env:GB_ADMIN_TOKEN"
    return "", ""


def http_get(url: str, token: str, timeout: float) -> tuple[int, str]:
    headers = {"Authorization": f"Bearer {token}"} if token else {}
    req = urllib.request.Request(url, headers=headers, method="GET")
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            return resp.status, resp.read().decode("utf-8", errors="replace")
    except urllib.error.HTTPError as e:
        return e.code, e.read().decode("utf-8", errors="replace")
    except (urllib.error.URLError, OSError, TimeoutError) as e:
        return 0, str(e)


def main() -> int:
    ap = argparse.ArgumentParser(description="gb_server admin 端点巡检")
    ap.add_argument("--host", default="127.0.0.1", help="admin 监听地址（默认 127.0.0.1）")
    ap.add_argument("--ports", default=",".join(str(p) for p in DEFAULT_PORTS),
                    help="逗号分隔的 admin 端口（默认 20091,20092,20093,20094）")
    ap.add_argument("--token", default="", help="Bearer token（优先于其它来源）")
    ap.add_argument("--token-file", default="", help="token 文件路径")
    ap.add_argument("--timeout", type=float, default=2.0, help="单次请求超时秒数（默认 2）")
    ap.add_argument("--json", action="store_true", help="输出 JSON（便于 CI 解析）")
    args = ap.parse_args()

    try:
        ports = [int(x.strip()) for x in args.ports.split(",") if x.strip()]
    except ValueError:
        print("[ERROR] --ports 需为逗号分隔的整数", file=sys.stderr)
        return 2
    if not ports:
        print("[ERROR] --ports 为空", file=sys.stderr)
        return 2

    token, token_src = find_token(args.token, args.token_file)
    results: list[dict] = []
    for port in ports:
        base = f"http://{args.host}:{port}"
        item: dict = {"port": port, "app": APP_NAMES.get(port, ""), "checks": []}

        def add(name: str, path: str, want: int, need_token: bool = False,
                must_contain: str = "", must_json: str = "") -> None:
            status, body = http_get(base + path, token if need_token else "", args.timeout)
            detail = ""
            ok = status == want
            if ok and must_contain and must_contain not in body:
                ok, detail = False, f"响应缺少 {must_contain}"
            if ok and must_json:
                try:
                    obj = json.loads(body)
                    if obj.get(must_json) not in ("ok", "ready"):
                        ok, detail = False, f"{must_json}={obj.get(must_json)}"
                except (ValueError, AttributeError):
                    ok, detail = False, "响应不是合法 JSON"
            if not ok and not detail:
                detail = f"HTTP {status}" if status else "连接失败"
            item["checks"].append({"name": name, "ok": ok, "http": status, "detail": detail})

        add("healthz", "/healthz", 200, must_json="status")
        add("livez", "/livez", 200)
        add("readyz", "/readyz", 200, must_json="status")
        if token:
            add("metrics", "/metrics", 200, need_token=True, must_contain="gb_uptime_seconds")
            add("version", "/version", 200, need_token=True)
        results.append(item)

    failed = sum(1 for r in results for c in r["checks"] if not c["ok"])
    if args.json:
        print(json.dumps({"token_source": token_src or "(none)", "failed": failed,
                          "results": results}, ensure_ascii=False, indent=2))
    else:
        print(f"=== gb_server 巡检  host={args.host}  token={token_src or '(未提供，跳过鉴权项)'} ===")
        for r in results:
            tag = f"{r['app']:<8}" if r["app"] else " " * 8
            cells = "  ".join(f"{c['name']}={'OK' if c['ok'] else 'FAIL(' + c['detail'] + ')'}"
                              for c in r["checks"])
            print(f"  :{r['port']}  {tag} {cells}")
        if not token:
            print("  [WARN] 未提供 token，/metrics 与 /version 未检查")
        print(f"=== 结果: {'全部通过' if failed == 0 else str(failed) + ' 项失败'} ===")
    return 0 if failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
