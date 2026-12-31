#!/usr/bin/env bash
# 生成 Lua(sol2) 注册代码到 cpp_services/protobuf/register_lua/assembly_script-proto_msg.cpp。
# 需要 Python 3 + protobuf 包；可从任意目录执行（脚本按自身位置解析路径）。
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
exec python3 "${SCRIPT_DIR}/proto_to_lua.py" "$@"
