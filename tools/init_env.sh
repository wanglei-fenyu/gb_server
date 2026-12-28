#!/usr/bin/env bash
# 生成/补全 resource/config/.env，并同步 deploy/prometheus/secrets/admin_token（等价于 tools/init_env.bat）。
#
# 幂等：已有 .env 时保留已填值；补 GB_ADVERTISE_IP / 中间件默认值、清理模板遗留的
# SVC_NAME / SVC_NATS_QUEUE、占位 token 自动替换为随机值。
#
# 用法：
#   tools/init_env.sh                          # 自动探测本机 IP
#   tools/init_env.sh --host-ip 192.168.31.186 # 指定对外宣告 IP
#   tools/init_env.sh --force-token            # 强制重新生成 admin token
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

if command -v python3 >/dev/null 2>&1; then
    PY=python3
elif command -v python >/dev/null 2>&1; then
    PY=python
else
    echo "ERROR: python3/python not found in PATH" >&2
    exit 1
fi

exec "${PY}" "${SCRIPT_DIR}/init_env.py" "$@"
