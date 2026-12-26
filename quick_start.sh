#!/bin/sh
# quick_start.sh — 改 tools/quick_start.py 顶部的 LAYOUT 即可启动任意多实例
DIR="$(cd "$(dirname "$0")" && pwd)"
exec python3 "$DIR/tools/quick_start.py" "$@"
