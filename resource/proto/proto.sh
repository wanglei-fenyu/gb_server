#!/bin/bash
# Generate C++ and Go protobuf code from resource/proto/**/*.proto.
#
# Layout (see proto/README.md):
#   - proto source is grouped by functional domain (auth/, session/, route/, player/, ...);
#   - C++ output mirrors the domain directories: cpp_services/protobuf/<domain>/<name>.pb.{h,cc};
#     include root is cpp_services/protobuf, e.g. `#include "auth/auth.pb.h"`;
#   - Go output is ONE package (go_services/protobuf, package msgpb) regardless of source dir;
#     file names are the proto basenames, so basenames must stay globally unique.
set -euo pipefail
cd "$(dirname "$0")"

case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*) PROTOC="../../tools/protoc.exe" ;;
    *)                    PROTOC="../../tools/protoc" ;;
esac

SRC_PROTO=$(find . -name '*.proto' | sed 's|^\./||' | sort)
if [ -z "$SRC_PROTO" ]; then
    echo "[proto] no .proto files found" >&2
    exit 1
fi

mkdir -p ../../cpp_services/protobuf
# shellcheck disable=SC2086
"$PROTOC" --proto_path=. --cpp_out=../../cpp_services/protobuf/ $SRC_PROTO

bash ./proto_go.sh
