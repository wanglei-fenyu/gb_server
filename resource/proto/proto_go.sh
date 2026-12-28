#!/bin/bash
# 由 resource/proto/*.proto 生成 Go 侧 protobuf 代码到 go_services/protobuf/。
# 与 C++ 侧 proto.sh 对应；proto.sh 会在末尾自动调用本脚本。
set -euo pipefail
cd "$(dirname "$0")"
ROOT="$(cd ../.. && pwd)"

# Windows（Git Bash / MSYS）下 tools/protoc 是 Linux 包装脚本，必须用 protoc.exe。
case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*) PROTOC="$ROOT/tools/protoc.exe"; EXT=".exe" ;;
    *)                    PROTOC="$ROOT/tools/protoc";    EXT="" ;;
esac
PLUGIN="$ROOT/tools/protoc-gen-go$EXT"
if [ ! -x "$PLUGIN" ]; then
    echo "[proto_go] 编译 protoc-gen-go 插件 ..."
    (cd "$ROOT/go_services" && go build -o "$PLUGIN" google.golang.org/protobuf/cmd/protoc-gen-go)
fi

mkdir -p "$ROOT/go_services/protobuf"
"$PROTOC" --proto_path=. \
    --plugin=protoc-gen-go="$PLUGIN" \
    --go_out="$ROOT/go_services/protobuf" \
    --go_opt=paths=source_relative \
    *.proto
echo "[proto_go] 生成完成: go_services/protobuf/"
