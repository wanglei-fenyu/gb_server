#!/bin/sh
# server_panel.sh - open the gb_server control panel (local web UI, services run without console windows)
DIR="$(cd "$(dirname "$0")" && pwd)"
exec python3 "$DIR/tools/server_panel.py" "$@"
