#!/usr/bin/env bash
# start_robot.sh - configurable test/load robot
# Reads resource/config/robot.yml by default (including target.login_url).
# Use -login URL or -i ID to override the login target explicitly.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
CFG="$ROOT/resource/config/config.yml"
INSTANCE_ID=""
EXTRA_ARGS=()

while [[ $# -gt 0 ]]; do
    case "$1" in
        -i) INSTANCE_ID="$2"; shift 2 ;;
        -c) EXTRA_ARGS+=(-config "$2"); shift 2 ;;
        -u|-p|-n|-t|-login)
            key="$1"
            case "$key" in
                -t) EXTRA_ARGS+=(-timeout "${2}") ;;
                *) EXTRA_ARGS+=("$key" "$2") ;;
            esac
            shift 2 ;;
        -h|--help)
            echo "Usage: $0 [-i ID] [-login URL] [-c ROBOT_YML] [-u USER] [-p PASS] [-n COUNT] [-t TIMEOUT] [robot flags...]"
            echo "  robot flags: -cases 1,2,3 | -dry-run | -list | -concurrency N | -duration 30s"
            echo "               -keep-alive [-ping-interval 5s] [-echo-interval 2s] (Ctrl+C to stop)"
            exit 0 ;;
        *) EXTRA_ARGS+=("$1"); shift ;;
    esac
done

if [[ -n "$INSTANCE_ID" ]]; then
    PORT_STRIDE="$(awk '/^port_stride:/ {print $2; exit}' "$CFG")"
    GO_HTTP_BASE="$(awk '/^  go_http:/ {print $2; exit}' "$CFG")"
    LOGIN_HTTP=$((GO_HTTP_BASE + 5 * PORT_STRIDE + INSTANCE_ID - 1))
    EXTRA_ARGS=(-login "http://127.0.0.1:$LOGIN_HTTP" "${EXTRA_ARGS[@]}")
fi

ROBOT="$ROOT/go_services/bin/robot"
if [[ ! -x "$ROBOT" ]]; then
    echo "ERROR: 未找到 $ROBOT" >&2
    echo "       先编译：cd go_services && go build -trimpath -o bin/robot ./cmd/robot" >&2
    exit 1
fi

echo "Running robot: args=${EXTRA_ARGS[*]:-}"
"$ROBOT" "${EXTRA_ARGS[@]}"
