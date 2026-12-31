#!/bin/bash
# Generate Go protobuf code for all resource/proto/**/*.proto into go_services/protobuf/.
#
# All .proto files share `option go_package = "gbserver/go_services/protobuf;msgpb";`
# so the generated files stay in one Go package even though the sources are grouped
# into domain directories. Generated file names are the proto basenames (must be unique).
set -euo pipefail
cd "$(dirname "$0")"
ROOT="$(cd ../.. && pwd)"

case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*) PROTOC="$ROOT/tools/protoc.exe"; EXT=".exe" ;;
    *)                    PROTOC="$ROOT/tools/protoc";    EXT="" ;;
esac
PLUGIN="$ROOT/tools/protoc-gen-go$EXT"
if [ ! -x "$PLUGIN" ]; then
    echo "[proto_go] building protoc-gen-go ..."
    (cd "$ROOT/go_services" && go build -o "$PLUGIN" google.golang.org/protobuf/cmd/protoc-gen-go)
fi

SRC_PROTO=$(find . -name '*.proto' | sed 's|^\./||' | sort)
mkdir -p "$ROOT/go_services/protobuf"
# shellcheck disable=SC2086
"$PROTOC" --proto_path=. \
    --plugin=protoc-gen-go="$PLUGIN" \
    --go_out="$ROOT/go_services" \
    --go_opt=paths=import \
    --go_opt=module=gbserver/go_services \
    $SRC_PROTO
echo "[proto_go] generated: go_services/protobuf/"
