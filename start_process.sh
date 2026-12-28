#!/bin/sh
# start_process.sh — 启动单个服务进程（Linux / macOS）
# Usage: ./start_process.sh -s <db|game|scene|gateway|login|mail|chat> [-t Debug|Release] [-i instance_id] [-g group_id] [-w weight] [-e env_file]
#        ./start_process.sh -n <exe_name> -t <Debug|Release> [-a app_type] [-i instance_id] [-g group_id] [-w weight] [-e env_file]
#
# -g <组号>  仅 game / gateway 有效（1..100，默认 1）：决定实例写 etcd 哪个组键、和谁组队
# -w <权重>  仅 game 有效（1..100，默认 1）：机器性能权重，db 汇总为组权重并按有效容量分流
#
# Lua 入口按服务自动推导（config.yml 中 lua.entry 非空时以配置为准）：
#   db      -> script/server/db/main.lua
#   game    -> script/server/game/main.lua
#   scene   -> script/server/scene/main.lua
#   gateway -> script/server/gateway/main.lua
# Go 服务（login=5, mail=6, chat=7）从 go_services/bin 启动，不加载 Lua
set -e

# 项目根目录 = 本脚本所在目录
PROJECT_ROOT="$(cd "$(dirname "$0")" && pwd)"
cd "$PROJECT_ROOT"
RES_PATH="$PROJECT_ROOT/resource"
ENV_FILE=""

# 默认值
BUILD_TYPE=""
EXE_NAME=""
SERVER_PRESET=""
APP_TYPE_VALUE=""
INSTANCE_ID="1"
GROUP_ID=""
WEIGHT=""

show_help() {
    echo "Usage: $0 [OPTIONS]"
    echo "Options:"
    echo "  -s, --server NAME    Server preset: db, game, scene, gateway, login, mail, chat"
    echo "  -n, --name NAME      Executable name, e.g., game_server"
    echo "  -t, --type TYPE      Build type: Debug or Release (default: prompt if missing)"
    echo "  -i, --instance ID    Instance id 1..100 (default: 1; port = base + app_type*stride + id - 1)"
    echo "  -g, --group ID       Group id 1..100 (default: 1; only game / gateway use it)"
    echo "  -w, --weight N       Machine weight 1..100 (default: 1; only game uses it)"
    echo "  -e, --env FILE       .env path (default: resource/config/.env)"
    echo "  -a, --app-type N     APP_TYPE value (only meaningful with -n; preset sets it automatically)"
    echo "  -h, --help           Show this help message"
    echo
    echo "Examples:"
    echo "  $0 -s login -t Debug"
    echo "  $0 -s game -t Debug -i 2 -g 2 -w 3"
    echo "  $0 -s gateway -t Debug -i 2 -g 2"
    echo "  $0 -s mail -t Debug"
    echo "  $0 -n game_server -t Debug -a 2"
    exit 0
}

# 解析命令行参数
while [ $# -gt 0 ]; do
    case "$1" in
        -s|--server)
            [ $# -ge 2 ] || { echo "ERROR: $1 requires an argument"; exit 2; }
            SERVER_PRESET="$2"
            shift 2
            ;;
        -n|--name)
            [ $# -ge 2 ] || { echo "ERROR: $1 requires an argument"; exit 2; }
            EXE_NAME="$2"
            shift 2
            ;;
        -t|--type)
            [ $# -ge 2 ] || { echo "ERROR: $1 requires an argument"; exit 2; }
            BUILD_TYPE="$2"
            shift 2
            ;;
        -i|--instance)
            [ $# -ge 2 ] || { echo "ERROR: $1 requires an argument"; exit 2; }
            INSTANCE_ID="$2"
            shift 2
            ;;
        -g|--group)
            [ $# -ge 2 ] || { echo "ERROR: $1 requires an argument"; exit 2; }
            GROUP_ID="$2"
            shift 2
            ;;
        -w|--weight)
            [ $# -ge 2 ] || { echo "ERROR: $1 requires an argument"; exit 2; }
            WEIGHT="$2"
            shift 2
            ;;
        -e|--env)
            [ $# -ge 2 ] || { echo "ERROR: $1 requires an argument"; exit 2; }
            ENV_FILE="$2"
            shift 2
            ;;
        -a|--app-type)
            [ $# -ge 2 ] || { echo "ERROR: $1 requires an argument"; exit 2; }
            APP_TYPE_VALUE="$2"
            shift 2
            ;;
        -h|--help)
            show_help
            ;;
        *)
            echo "Unknown option: $1"
            show_help
            ;;
    esac
done

# 交互式获取构建类型（如果未通过参数提供）
if [ -z "$BUILD_TYPE" ]; then
    echo "Build type not specified."
    while true; do
        printf "Enter build type (Debug/Release): "
        read -r BUILD_TYPE
        case "$BUILD_TYPE" in
            Debug|Release) break ;;
            *) echo "Invalid input. Please enter 'Debug' or 'Release'." ;;
        esac
    done
fi
case "$BUILD_TYPE" in
    Debug|Release) ;;
    *) echo "ERROR: Build type must be Debug or Release, got $BUILD_TYPE"; exit 2 ;;
esac

# 校验实例号 1..100
case "$INSTANCE_ID" in
    ''|*[!0-9]*) echo "ERROR: Instance id must be 1..100, got $INSTANCE_ID"; exit 2 ;;
esac
if [ "$INSTANCE_ID" -lt 1 ] || [ "$INSTANCE_ID" -gt 100 ]; then
    echo "ERROR: Instance id must be 1..100, got $INSTANCE_ID"; exit 2
fi
# 校验可选的组号 / 权重（1..100；不传则用程序默认 1）
if [ -n "$GROUP_ID" ]; then
    case "$GROUP_ID" in ''|*[!0-9]*) echo "ERROR: Group id must be 1..100, got $GROUP_ID"; exit 2 ;; esac
    if [ "$GROUP_ID" -lt 1 ] || [ "$GROUP_ID" -gt 100 ]; then
        echo "ERROR: Group id must be 1..100, got $GROUP_ID"; exit 2
    fi
fi
if [ -n "$WEIGHT" ]; then
    case "$WEIGHT" in ''|*[!0-9]*) echo "ERROR: Weight must be 1..100, got $WEIGHT"; exit 2 ;; esac
    if [ "$WEIGHT" -lt 1 ] || [ "$WEIGHT" -gt 100 ]; then
        echo "ERROR: Weight must be 1..100, got $WEIGHT"; exit 2
    fi
fi

# 服务预设（server_name -> exe_name, APP_TYPE, Lua 入口）
if [ -n "$SERVER_PRESET" ]; then
    case "$SERVER_PRESET" in
        db)
            EXE_NAME="db_server"
            APP_TYPE_VALUE="1"
            LUA_ENTRY="server/db/main.lua"
            ;;
        game)
            EXE_NAME="game_server"
            APP_TYPE_VALUE="2"
            LUA_ENTRY="server/game/main.lua"
            ;;
        scene)
            EXE_NAME="scene_server"
            APP_TYPE_VALUE="3"
            LUA_ENTRY="server/scene/main.lua"
            ;;
        gateway)
            EXE_NAME="gateway_server"
            APP_TYPE_VALUE="4"
            LUA_ENTRY="server/gateway/main.lua"
            ;;
        login)
            EXE_NAME="login-server"
            APP_TYPE_VALUE="5"
            GO_SVC="1"
            ;;
        mail)
            EXE_NAME="mail-server"
            APP_TYPE_VALUE="6"
            GO_SVC="1"
            ;;
        chat)
            EXE_NAME="chat-server"
            APP_TYPE_VALUE="7"
            GO_SVC="1"
            ;;
        *)
            echo "ERROR: Unknown server preset: $SERVER_PRESET"
            echo "       Available: db, game, scene, gateway, login, mail, chat"
            exit 2
            ;;
    esac
fi

# 交互式获取可执行文件名（如果未通过参数提供）
if [ -z "$EXE_NAME" ]; then
    echo "Executable name not specified."
    printf "Enter executable name (e.g., login_server): "
    read -r EXE_NAME
    if [ -z "$EXE_NAME" ]; then
        echo "ERROR: Executable name cannot be empty."
        exit 1
    fi
fi

# 未用预设且未显式指定 APP_TYPE 时，补问（默认 0=Global）
if [ -z "$APP_TYPE_VALUE" ] && [ -z "$SERVER_PRESET" ]; then
    printf "APP_TYPE value (e.g., 1=db, 2=game, 3=scene, 4=gateway, 5=login, 6=mail, 7=chat; default 0): "
    read -r APP_TYPE_VALUE
    APP_TYPE_VALUE=${APP_TYPE_VALUE:-0}
fi
case "$APP_TYPE_VALUE" in
    ''|*[!0-9]*) echo "ERROR: APP_TYPE must be a number, got $APP_TYPE_VALUE"; exit 2 ;;
esac

if [ -z "$ENV_FILE" ]; then
    ENV_FILE="$RES_PATH/config/.env"
fi

# 构建可执行文件完整路径（注意 C++ 路径中有两个 BUILD_TYPE；Go 服务在 go_services/bin）
if [ -n "$GO_SVC" ]; then
    CLIENT_EXE="$PROJECT_ROOT/go_services/bin/$EXE_NAME"
else
    CLIENT_EXE="$PROJECT_ROOT/build/$BUILD_TYPE/$BUILD_TYPE/bin/$EXE_NAME"
fi
# 兼容 Git Bash / MSYS：二进制可能带 .exe 后缀
if [ ! -f "$CLIENT_EXE" ] && [ -f "$CLIENT_EXE.exe" ]; then
    CLIENT_EXE="$CLIENT_EXE.exe"
fi

echo "Starting server..."
echo "Build type: $BUILD_TYPE"
echo "Executable: $CLIENT_EXE"
echo "Resource:   $RES_PATH"
echo "Instance:   $INSTANCE_ID"
echo "Group:      ${GROUP_ID:-1}   (only game / gateway register group keys)"
echo "Weight:     ${WEIGHT:-1}   (only game)"
echo "Lua entry:  script/${LUA_ENTRY:-<由 lua.entry / 服务名推导>}"
echo

# 检查可执行文件是否存在
if [ ! -f "$CLIENT_EXE" ]; then
    echo "ERROR: Executable not found at $CLIENT_EXE"
    exit 1
fi

# 敏感值默认从 resource/config/.env 读取（进程环境变量优先、.env 兜底）
if [ ! -f "$ENV_FILE" ]; then
    echo "ERROR: $ENV_FILE not found."
    echo "       Copy resource/config/.env.example to resource/config/.env and fill GB_ADMIN_TOKEN / GB_PG_PASSWORD / etc."
    exit 1
fi

EXTRA_ARGS=""
[ -n "$GROUP_ID" ] && EXTRA_ARGS="$EXTRA_ARGS -g $GROUP_ID"
[ -n "$WEIGHT" ] && EXTRA_ARGS="$EXTRA_ARGS -w $WEIGHT"
# shellcheck disable=SC2086
"$CLIENT_EXE" -t "$APP_TYPE_VALUE" -i "$INSTANCE_ID" -r "$RES_PATH" -e "$ENV_FILE" $EXTRA_ARGS
