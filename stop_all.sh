#!/bin/sh
# stop_all.sh — 一键优雅关闭整套服务器（Linux / macOS）
# 与 start_all.sh 配套：优先按 .pids 精确发 SIGTERM，最多等 15 秒后兜底 KILL。
# 也可用 tools/gen_deploy.py 生成目录下的 stop_all.sh 停多实例部署。
set -u

ROOT="$(cd "$(dirname "$0")" && pwd)"
PIDS_FILE="$ROOT/.pids"

if [ -f "$ROOT/.start_all.pid" ]; then
    SPAWN="$(cat "$ROOT/.start_all.pid")"
    kill -TERM "$SPAWN" 2>/dev/null || true   # 触发 start_all.sh 的 trap 转发
fi

if [ ! -f "$PIDS_FILE" ]; then
    echo "[stop_all] 未找到 $PIDS_FILE（可能已停止）。当前相关进程："
    pgrep -af "$ROOT/build/" || true
    echo "如需强制清理：pkill -TERM -f 'db_server|game_server|scene_server|gateway_server|login-server|mail-server|chat-server'"
    exit 0
fi

PIDS="$(cat "$PIDS_FILE")"
for p in $PIDS; do kill -TERM "$p" 2>/dev/null || true; done
i=0
while [ "$i" -lt 15 ]; do
    alive=0
    for p in $PIDS; do kill -0 "$p" 2>/dev/null && alive=1; done
    [ "$alive" -eq 0 ] && break
    sleep 1
    i=$((i + 1))
done
for p in $PIDS; do kill -KILL "$p" 2>/dev/null || true; done
rm -f "$PIDS_FILE" "$ROOT/.start_all.pid"
echo "[stop_all] 已停止"
