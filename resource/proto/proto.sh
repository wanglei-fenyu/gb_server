#!/bin/bash

# 定义源文件模式
SRC_PROTO="*.proto"

# Windows（Git Bash / MSYS）下 tools/protoc 是 Linux 包装脚本，必须用 protoc.exe。
case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*) PROTOC="../../tools/protoc.exe" ;;
    *)                    PROTOC="../../tools/protoc" ;;
esac

# 生成 C++ 代码到 ../../cpp_services/protobuf/ 目录
mkdir -p ../../cpp_services/protobuf
"$PROTOC" --proto_path=. --cpp_out=../../cpp_services/protobuf/ $SRC_PROTO

# 生成 Go 代码到 ../../go_services/protobuf/ 目录（protoc-gen-go 按需编译，不入库）
bash ./proto_go.sh
