#!/bin/sh
# start_all.sh — 一键启动整套服务器（Linux / macOS）
# Usage: ./start_all.sh [-t Debug|Release] [-i instance_id] [-g group_id] [-w weight]
# 默认 Debug、instance_id=1；-g 组号（默认 1，传给 game/gateway）、-w 权重（默认 1，传给 game）。
# 多实例(-i >1)需先确保 config.yml 的 instances 段包含该实例号，
# 或使用 tools/gen_deploy.py 生成部署目录后运行其中的 start_all.sh / stop_all.sh。
# 停止用 ./stop_all.sh（按 .pids 精确 TERM），也可对本脚本发 SIGTERM 转发给全部实例。
set -e

ROOT="$(cd "$(dirname "$0")" && pwd)"
cd "$ROOT"
BUILD_TYPE="Debug"
INSTANCE_ID="1"
GROUP_ID="1"
WEIGHT="1"

while [ $# -gt 0 ]; do
    case "$1" in
        -t|--type)     BUILD_TYPE="$2"; shift 2 ;;
        -i|--instance) INSTANCE_ID="$2"; shift 2 ;;
        -g|--group)    GROUP_ID="$2"; shift 2 ;;
        -w|--weight)   WEIGHT="$2"; shift 2 ;;
        -h|--help)
            echo "Usage: $0 [-t Debug|Release] [-i instance_id] [-g group_id] [-w weight]"
            echo "For multi-instance deployment, prefer tools/gen_deploy.py + deploy/start_all.sh|stop_all.sh"
            exit 0 ;;
        *) echo "Unknown option: $1"; exit 2 ;;
    esac
done

case "$BUILD_TYPE" in
    Debug|Release) ;;
    *) echo "ERROR: Build type must be Debug or Release, got $BUILD_TYPE"; exit 2 ;;
esac
case "$INSTANCE_ID" in
    ''|*[!0-9]*) echo "ERROR: Instance id must be 1..100"; exit 2 ;;
esac
if [ "$INSTANCE_ID" -lt 1 ] || [ "$INSTANCE_ID" -gt 100 ]; then
    echo "ERROR: Instance id must be 1..100"; exit 2
fi
case "$GROUP_ID" in ''|*[!0-9]*) echo "ERROR: Group id must be 1..100, got $GROUP_ID"; exit 2 ;; esac
if [ "$GROUP_ID" -lt 1 ] || [ "$GROUP_ID" -gt 100 ]; then
    echo "ERROR: Group id must be 1..100, got $GROUP_ID"; exit 2
fi
case "$WEIGHT" in ''|*[!0-9]*) echo "ERROR: Weight must be 1..100, got $WEIGHT"; exit 2 ;; esac
if [ "$WEIGHT" -lt 1 ] || [ "$WEIGHT" -gt 100 ]; then
    echo "ERROR: Weight must be 1..100, got $WEIGHT"; exit 2
fi

RES="$ROOT/resource"
ENV_FILE="$RES/config/.env"
CFG_FILE="$RES/config/config.yml"
BIN_DIR="$ROOT/build/$BUILD_TYPE/$BUILD_TYPE/bin"
GO_BIN_DIR="$ROOT/go_services/bin"

if [ ! -f "$ENV_FILE" ]; then
    echo "ERROR: $ENV_FILE not found."
    echo "       cp resource/config/.env.example resource/config/.env and fill required keys."
    exit 1
fi
if [ ! -f "$CFG_FILE" ]; then
    echo "ERROR: $CFG_FILE not found."
    exit 1
fi
for exe in db_server game_server scene_server gateway_server; do
    if [ ! -f "$BIN_DIR/$exe" ]; then
        echo "ERROR: Missing C++ exe: $BIN_DIR/$exe"
        echo "       Build first: ./build.sh  (or cmake --build --preset conan-debug --parallel)"
        exit 1
    fi
done

# admin 端口提示按 config.yml 的 port_bases.admin + app_type * port_stride + (id - 1) 计算，
# 不在脚本里写死基准端口，避免与配置漂移。app_type 为连续 APP_TYPE：
#   db=1  game=2  scene=3  gateway=4  login=5  mail=6  chat=7
PORT_STRIDE=$(awk '/^port_stride:/ {gsub(/[^0-9]/, "", $0); print; exit}' "$CFG_FILE")
ADMIN_BASE=$(awk '/^port_bases:/ {in_b=1; next}
                  in_b && /^[[:space:]]+admin:/ {gsub(/[^0-9]/, "", $0); print; exit}
                  in_b && /^[^[:space:]#]/ {in_b=0}' "$CFG_FILE")
GO_HTTP_BASE=$(awk '/^port_bases:/ {in_b=1; next}
                    in_b && /^[[:space:]]+go_http:/ {gsub(/[^0-9]/, "", $0); print; exit}
                    in_b && /^[^[:space:]#]/ {in_b=0}' "$CFG_FILE")
PORT_STRIDE=${PORT_STRIDE:-100}
ADMIN_BASE=${ADMIN_BASE:-30000}
GO_HTTP_BASE=${GO_HTTP_BASE:-18000}
case "$PORT_STRIDE" in ''|*[!0-9]*) echo "ERROR: config.yml 的 port_stride 非法: $PORT_STRIDE"; exit 2 ;; esac
case "$ADMIN_BASE" in ''|*[!0-9]*) echo "ERROR: config.yml 的 port_bases.admin 非法: $ADMIN_BASE"; exit 2 ;; esac

OFFSET=$((INSTANCE_ID - 1))
DB_ADM=$((ADMIN_BASE + 1 * PORT_STRIDE + OFFSET))
GAME_ADM=$((ADMIN_BASE + 2 * PORT_STRIDE + OFFSET))
SCENE_ADM=$((ADMIN_BASE + 3 * PORT_STRIDE + OFFSET))
GW_ADM=$((ADMIN_BASE + 4 * PORT_STRIDE + OFFSET))
LOGIN_HTTP=$((GO_HTTP_BASE + 5 * PORT_STRIDE + OFFSET))
MAIL_HTTP=$((GO_HTTP_BASE + 6 * PORT_STRIDE + OFFSET))
CHAT_HTTP=$((GO_HTTP_BASE + 7 * PORT_STRIDE + OFFSET))

echo "Starting gb_server  [Build=$BUILD_TYPE, Instance=$INSTANCE_ID, Group=$GROUP_ID, Weight=$WEIGHT]"
echo "  db      admin=127.0.0.1:$DB_ADM"
echo "  game    admin=127.0.0.1:$GAME_ADM"
echo "  scene   admin=127.0.0.1:$SCENE_ADM"
echo "  gateway admin=127.0.0.1:$GW_ADM"
echo "  login   go_http=:$LOGIN_HTTP (if built)"
echo "  mail    go_http=:$MAIL_HTTP (if built)"
echo "  chat    go_http=:$CHAT_HTTP (if built)"

PIDS=""
"$BIN_DIR/db_server"      -t 1 -i "$INSTANCE_ID" -r "$RES" -e "$ENV_FILE" &
PIDS="$PIDS $!"
"$BIN_DIR/game_server"    -t 2 -i "$INSTANCE_ID" -r "$RES" -e "$ENV_FILE" -g "$GROUP_ID" -w "$WEIGHT" &
PIDS="$PIDS $!"
"$BIN_DIR/scene_server"   -t 3 -i "$INSTANCE_ID" -r "$RES" -e "$ENV_FILE" &
PIDS="$PIDS $!"
"$BIN_DIR/gateway_server" -t 4 -i "$INSTANCE_ID" -r "$RES" -e "$ENV_FILE" -g "$GROUP_ID" &
PIDS="$PIDS $!"

for svc in "login:5:$LOGIN_HTTP" "mail:6:$MAIL_HTTP" "chat:7:$CHAT_HTTP"; do
    name="${svc%%:*}"; rest="${svc#*:}"; app_type="${rest%%:*}"; port="${rest#*:}"
    exe="$GO_BIN_DIR/$name-server"
    if [ -f "$exe" ]; then
        "$exe" -t "$app_type" -i "$INSTANCE_ID" -r "$RES" -e "$ENV_FILE" &
        PIDS="$PIDS $!"
    else
        echo "[SKIP] Go $name-server not found: $exe (build with: cd go_services && go build -o bin/$name-server ./cmd/$name)"
    fi
done

printf '%s\n' "$PIDS" > "$ROOT/.pids"
echo $$ > "$ROOT/.start_all.pid"
echo "PIDs:$PIDS"
echo "Check health: python3 $ROOT/tools/check_health.py --ports $GW_ADM,$SCENE_ADM,$GAME_ADM,$DB_ADM"
echo "Stop all: ./stop_all.sh   (or kill -TERM $PIDS)"
forward_term() {
    echo "[start_all] 收到终止信号，向所有实例转发 SIGTERM ..."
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
    rm -f "$ROOT/.pids" "$ROOT/.start_all.pid"
    exit 0
}
trap forward_term INT TERM
wait
