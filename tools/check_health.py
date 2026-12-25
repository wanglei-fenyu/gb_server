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
  python tools/check_health.py                      # 默认按 config.yml 展开全部实例的 admin 端口
  python tools/check_health.py --ports 30300,30700,30500,30000 --token-file deploy/prometheus/secrets/admin_token
  python tools/check_health.py --ports 30300,30301,30700 --json
  python tools/check_health.py --host 127.0.0.1 --timeout 2

退出码：0 = 全部通过（允许 WARN）；1 = 至少一项 FAIL；2 = 参数/使用错误。
适合放进 cron / systemd timer / CI 冒烟 / 发布后验收。
"""
from __future__ import annotations

import argparse
import json
import os
import re
import sys
import urllib.error
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
FALLBACK_PORTS = [30300, 30700, 30500, 30000]
FALLBACK_NAMES = {30300: "login1", 30700: "gateway1", 30500: "space1", 30000: "dbmgr1"}


def load_admin_endpoints(config_path: Path) -> tuple[list[int], dict[int, str]]:
    """按 config.yml 展开全部实例的 admin 端口，与 C++/Go 加载器同一公式。

    port = port_bases.admin + type_slot(app_type) * port_stride + (instance_id - 1)
    type_slot 为 APP_TYPE 唯一 bit 的序号（bit_length - 1）。
    解析失败时回退到内置的「单实例默认端口」，保证脚本在只有 tools/ 时也能跑。
    """
    try:
        text = config_path.read_text(encoding="utf-8")
    except OSError:
        return FALLBACK_PORTS, dict(FALLBACK_NAMES)
    m = re.search(r"^port_stride:\s*(\d+)\s*$", text, re.M)
    if not m:
        return FALLBACK_PORTS, dict(FALLBACK_NAMES)
    stride = int(m.group(1))

    admin_base = None
    in_bases = False
    for line in text.replace("\r\n", "\n").split("\n"):
        if line.startswith("port_bases:"):
            in_bases = True
            continue
        if in_bases:
            if line and not line[0].isspace():
                in_bases = False
            else:
                bm = re.match(r"\s+admin:\s*(\d+)\s*$", line)
                if bm:
                    admin_base = int(bm.group(1))
    if admin_base is None or not 1 <= stride <= 1000:
        return FALLBACK_PORTS, dict(FALLBACK_NAMES)

    # service_types.<app_type>: { name: xxx, ..., kinds: [...] }
    by_name: dict[str, int] = {}
    for line in text.replace("\r\n", "\n").split("\n"):
        tm = re.match(r"\s+(\d+):\s*\{([^}]*)\}", line)
        if not tm:
            continue
        body = tm.group(2)
        nm = re.search(r"name:\s*([\w-]+)", body)
        km = re.search(r"kinds:\s*\[([^\]]*)\]", body)
        if nm and km and "admin" in [k.strip() for k in km.group(1).split(",")]:
            by_name[nm.group(1)] = int(tm.group(1))

    ports: list[int] = []
    names: dict[int, str] = {}
    in_instances = False
    for line in text.replace("\r\n", "\n").split("\n"):
        if line.startswith("instances:"):
            in_instances = True
            continue
        if in_instances:
            if line and not line[0].isspace() and not line.lstrip().startswith("#"):
                in_instances = False
                continue
            im = re.match(r"\s+([\w-]+):\s*\[([^\]]*)\]", line)
            if not im:
                continue
            name = im.group(1)
            if name not in by_name:
                continue
            slot = by_name[name].bit_length() - 1
            for raw in im.group(2).split(","):
                raw = raw.strip()
                if not raw.isdigit():
                    continue
                iid = int(raw)
                port = admin_base + slot * stride + (iid - 1)
                if 1 <= port <= 65535 and port not in names:
                    ports.append(port)
                    names[port] = f"{name}{iid}"
    if not ports:
        return FALLBACK_PORTS, dict(FALLBACK_NAMES)
    return ports, names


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
    default_ports, app_names = load_admin_endpoints(ROOT / "res/config/config.yml")
    ap = argparse.ArgumentParser(description="gb_server admin 端点巡检")
    ap.add_argument("--host", default="127.0.0.1", help="admin 监听地址（默认 127.0.0.1）")
    ap.add_argument("--ports", default=",".join(str(p) for p in default_ports),
                    help="逗号分隔的 admin 端口（默认按 config.yml 展开全部实例）")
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
        item: dict = {"port": port, "app": app_names.get(port, ""), "checks": []}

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
