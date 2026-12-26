#!/usr/bin/env bash
# start_robot.sh — 一键全链路自测机器人
# 流程：注册 → 登录（含选址 / game 玩家登录）→ 连 gate → ping/pong → 客户端消息 → echo 回包
# 前置：start_all.sh 启动的 db/game/gateway/login 已就绪，且 go_services/bin/robot 已编译。
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
CFG="$ROOT/res/config/config.yml"
INSTANCE_ID=1
USERNAME=robot
PASSWORD=robot_pass
COUNT=3
TIMEOUT=5s

while [[ $# -gt 0 ]]; do
    case "$1" in
        -i) INSTANCE_ID="$2"; shift 2 ;;
        -u) USERNAME="$2"; shift 2 ;;
        -p) PASSWORD="$2"; shift 2 ;;
        -n) COUNT="$2"; shift 2 ;;
        -t) TIMEOUT="$2"; shift 2 ;;
        -h|--help)
            echo "Usage: $0 [-i ID] [-u USERNAME] [-p PASSWORD] [-n COUNT] [-t TIMEOUT]"
            exit 0 ;;
        *) echo "Unknown option: $1" >&2; exit 2 ;;
    esac
done

PORT_STRIDE="$(awk '/^port_stride:/ {print $2; exit}' "$CFG")"
GO_HTTP_BASE="$(awk '/^  go_http:/ {print $2; exit}' "$CFG")"
LOGIN_HTTP=$((GO_HTTP_BASE + 5 * PORT_STRIDE + INSTANCE_ID - 1))

ROBOT="$ROOT/go_services/bin/robot"
if [[ ! -x "$ROBOT" ]]; then
    echo "ERROR: 未找到 $ROBOT" >&2
    echo "       先编译：cd go_services && go build -trimpath -o bin/robot ./cmd/robot" >&2
    exit 1
fi

echo "Running robot: login=http://127.0.0.1:$LOGIN_HTTP user=$USERNAME n=$COUNT"
"$ROBOT" -login "http://127.0.0.1:$LOGIN_HTTP" -u "$USERNAME" -p "$PASSWORD" -n "$COUNT" -timeout "$TIMEOUT"
