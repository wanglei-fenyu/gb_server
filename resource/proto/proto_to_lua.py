#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
从 resource/proto/**/*.proto 生成 Lua(sol2) 注册代码。

产物：cpp_services/protobuf/register_lua/assembly_script-proto_msg.cpp
  - 一个模块实现单元（module gb.assembly.script），由构建系统按模块名自动归属 gb_assembly，
    因此放在 protobuf/register_lua 下不需要改 CMakeLists；
  - 生成物由 `resource/proto/proto.sh|bat` 之外单独运行（改 proto 后 C++/Go 生成完再跑本脚本）；
  - 可在任意目录运行（路径按脚本位置解析），Windows/Linux 通用。

依赖：Python 3 + protobuf（`pip install protobuf`，仅生成期需要）+ tools/protoc(.exe)。
用法：python3 resource/proto/proto_to_lua.py（Windows: resource\\proto\\register_sol.bat）
"""

from __future__ import annotations

import glob
import os
import subprocess
import sys
import tempfile
from pathlib import Path

from google.protobuf import descriptor_pb2
from google.protobuf.descriptor import FieldDescriptor

PROTO_DIR = Path(__file__).resolve().parent
REPO_ROOT = PROTO_DIR.parent.parent
TOOLS_DIR = REPO_ROOT / "tools"
OUTPUT_FILE = REPO_ROOT / "cpp_services" / "protobuf" / "register_lua" / "assembly_script-proto_msg.cpp"


def get_protoc_path() -> str:
    """protoc 位于仓库 tools/ 下；按平台选择可执行名。"""
    name = "protoc.exe" if sys.platform == "win32" else "protoc"
    path = TOOLS_DIR / name
    if not path.exists():
        sys.exit(f"[proto_to_lua] protoc not found: {path}")
    return str(path)


def collect_proto_files() -> list[str]:
    """递归收集按功能域分目录的 proto，返回相对 resource/proto 的 posix 路径（排序稳定）。"""
    files = sorted(
        Path(p).relative_to(PROTO_DIR).as_posix()
        for p in glob.glob(str(PROTO_DIR / "**" / "*.proto"), recursive=True)
    )
    if not files:
        sys.exit(f"[proto_to_lua] no .proto files under {PROTO_DIR}")
    return files


def generate_descriptor_set(proto_files: list[str]) -> descriptor_pb2.FileDescriptorSet:
    """调用 protoc 生成 FileDescriptorSet，用于反射全部消息/枚举。"""
    with tempfile.NamedTemporaryFile(suffix=".pb", delete=False) as tmp:
        tmp_path = tmp.name
    try:
        cmd = [
            get_protoc_path(),
            f"--descriptor_set_out={tmp_path}",
            f"--proto_path={PROTO_DIR}",
            *proto_files,
        ]
        # 用 proto 目录做 cwd，避免 protoc 对绝对路径/盘符的兼容性问题。
        result = subprocess.run(cmd, cwd=str(PROTO_DIR), capture_output=True, text=True)
        if result.returncode != 0:
            sys.exit(f"[proto_to_lua] protoc failed:\n{result.stderr}")
        file_desc_set = descriptor_pb2.FileDescriptorSet()
        with open(tmp_path, "rb") as f:
            file_desc_set.ParseFromString(f.read())
        return file_desc_set
    finally:
        if os.path.exists(tmp_path):
            os.remove(tmp_path)


def get_header_filenames_from_descriptors(file_descs) -> list[str]:
    """proto 路径 → 对应生成头文件（相对 cpp_services/protobuf 的 include 路径，如 common/common.pb.h）。"""
    return [file_desc.name.replace(".proto", ".pb.h") for file_desc in file_descs]


SCALAR_TYPES = {
    FieldDescriptor.TYPE_DOUBLE: "double",
    FieldDescriptor.TYPE_FLOAT: "float",
    FieldDescriptor.TYPE_INT64: "int64_t",
    FieldDescriptor.TYPE_UINT64: "uint64_t",
    FieldDescriptor.TYPE_INT32: "int32_t",
    FieldDescriptor.TYPE_FIXED64: "uint64_t",
    FieldDescriptor.TYPE_FIXED32: "uint32_t",
    FieldDescriptor.TYPE_BOOL: "bool",
    FieldDescriptor.TYPE_UINT32: "uint32_t",
    FieldDescriptor.TYPE_ENUM: "int",
    FieldDescriptor.TYPE_SFIXED32: "int32_t",
    FieldDescriptor.TYPE_SFIXED64: "int64_t",
    FieldDescriptor.TYPE_SINT32: "int32_t",
    FieldDescriptor.TYPE_SINT64: "int64_t",
    FieldDescriptor.TYPE_STRING: "std::string",
    FieldDescriptor.TYPE_BYTES: "std::string",
}


def generate_sol2_code(file_descs) -> list[str]:
    """遍历文件描述符，生成 Sol2 注册代码（当前 proto 均为空 package，Lua 名即消息名）。"""
    contents: list[str] = []

    def build_names(package: str, parts: list[str]) -> tuple[str, str]:
        full_lua = ".".join([package] + parts) if package else ".".join(parts)
        full_cpp = "::".join([package] + parts) if package else "::".join(parts)
        return full_lua, full_cpp

    def validate_field(message_desc, field) -> None:
        """当前生成器不支持的字段形态：显式报错，避免生成必然编译失败的绑定。"""
        if field.type == FieldDescriptor.TYPE_MESSAGE and field.message_type.GetOptions().map_entry:
            raise ValueError(
                f"map field is not supported by proto_to_lua: "
                f"{message_desc.full_name}.{field.name}"
            )
        if field.type == FieldDescriptor.TYPE_GROUP:
            raise ValueError(
                f"group field is not supported by proto_to_lua: "
                f"{message_desc.full_name}.{field.name}"
            )

    def register_enum(enum_desc, package: str, prefix_parts: list[str]) -> None:
        lua_name, cpp_name = build_names(package, prefix_parts + [enum_desc.name])
        content = f'scriptPtr->new_enum("{lua_name}",\n'
        for value in enum_desc.value:
            content += f'    "{value.name}", {cpp_name}::{value.name},\n'
        content = content.rstrip(",\n") + "\n);\n\n"
        contents.append(content)

    def register_message(message_desc, package: str, prefix_parts: list[str]) -> None:
        for enum_desc in message_desc.enum_type:
            register_enum(enum_desc, package, prefix_parts + [message_desc.name])

        lua_name, cpp_name = build_names(package, prefix_parts + [message_desc.name])

        content = (
            f'scriptPtr->new_usertype<{cpp_name}>("{lua_name}"\n'
            "\t,sol::base_classes\n"
            "\t,sol::bases<google::protobuf::Message>()\n"
            "\t,sol::call_constructor\n"
            f"\t,[](google::protobuf::Message* o)->{cpp_name}*{{ return static_cast<{cpp_name}*>(o); }}\n\t"
        )

        for field in message_desc.field:
            validate_field(message_desc, field)
            key = field.name.lower()

            if field.type == FieldDescriptor.TYPE_MESSAGE:
                type_name = field.type_name.lstrip(".").replace(".", "::")
            elif field.type == FieldDescriptor.TYPE_ENUM:
                type_name = field.type_name.lstrip(".").replace(".", "::")
            else:
                type_name = SCALAR_TYPES.get(field.type)
                if type_name is None:
                    raise ValueError(
                        f"unsupported field type in {message_desc.full_name}.{field.name}: {field.type}"
                    )

            if field.label == FieldDescriptor.LABEL_REPEATED:
                if field.type == FieldDescriptor.TYPE_MESSAGE:
                    content += f',"{key}_size",&{cpp_name}::{key}_size\n\t'
                    content += f',"clear_{key}",&{cpp_name}::clear_{key}\n\t'
                    content += f',"add_{key}",&{cpp_name}::add_{key}\n\t'
                    content += f',"mutable_{key}",[]({cpp_name}& o, int index)->{type_name}* {{ return o.mutable_{key}(index); }}\n\t'
                    content += f',"{key}",[](const {cpp_name}& o, int index)->const {type_name}& {{ return o.{key}(index); }}\n\t'
                elif field.type == FieldDescriptor.TYPE_STRING or field.type == FieldDescriptor.TYPE_BYTES:
                    content += f',"{key}_size",&{cpp_name}::{key}_size\n\t'
                    content += f',"clear_{key}",&{cpp_name}::clear_{key}\n\t'
                    content += f',"add_{key}",[]({cpp_name}& o, int index, const char* str)->void {{ o.add_{key}(str); }}\n\t'
                    content += f',"{key}",[](const {cpp_name}& o, int index)->const std::string& {{ return o.{key}(index); }}\n\t'
                else:
                    content += f',"{key}_size",&{cpp_name}::{key}_size\n\t'
                    content += f',"clear_{key}",&{cpp_name}::clear_{key}\n\t'
                    content += f',"{key}",[](const {cpp_name}& o, int index)->{type_name} {{ return o.{key}(index); }}\n\t'
                    content += f',"set_{key}",&{cpp_name}::set_{key}\n\t'
                    content += f',"add_{key}",&{cpp_name}::add_{key}\n\t'
            else:
                if field.type == FieldDescriptor.TYPE_MESSAGE:
                    content += f',"has_{key}",&{cpp_name}::has_{key}\n\t'
                    content += f',"clear_{key}",&{cpp_name}::clear_{key}\n\t'
                    content += f',"{key}",&{cpp_name}::{key}\n\t'
                    content += f',"release_{key}",&{cpp_name}::release_{key}\n\t'
                    content += f',"mutable_{key}",&{cpp_name}::mutable_{key}\n\t'
                    content += f',"set_allocated_{key}",&{cpp_name}::set_allocated_{key}\n\t'
                elif field.type == FieldDescriptor.TYPE_STRING or field.type == FieldDescriptor.TYPE_BYTES:
                    content += f',"clear_{key}",&{cpp_name}::clear_{key}\n\t'
                    content += f',"{key}",&{cpp_name}::{key}\n\t'
                    content += f',"set_{key}",[]({cpp_name}& o, const char* str)->void {{ o.set_{key}(str); }}\n\t'
                else:
                    content += f',"clear_{key}",&{cpp_name}::clear_{key}\n\t'
                    content += f',"{key}",&{cpp_name}::{key}\n\t'
                    content += f',"set_{key}",&{cpp_name}::set_{key}\n\t'

        content += ");\n\n"
        contents.append(content)

        for nested_type in message_desc.nested_type:
            register_message(nested_type, package, prefix_parts + [message_desc.name, nested_type.name])

    for file_desc in file_descs:
        pkg = file_desc.package
        for enum_type in file_desc.enum_type:
            register_enum(enum_type, pkg, [])
        for message_type in file_desc.message_type:
            register_message(message_type, pkg, [])

    return contents


def main() -> None:
    proto_files = collect_proto_files()
    file_desc_set = generate_descriptor_set(proto_files)
    file_descs = file_desc_set.file
    if not file_descs:
        sys.exit("[proto_to_lua] no file descriptors found")

    header_files = get_header_filenames_from_descriptors(file_descs)
    sol2_code = generate_sol2_code(file_descs)

    OUTPUT_FILE.parent.mkdir(parents=True, exist_ok=True)
    with open(OUTPUT_FILE, "w", encoding="utf-8", newline="\n") as f:
        f.write("// ============================================================================\n")
        f.write("// 由 resource/proto/proto_to_lua.py 生成，请勿手工编辑。\n")
        f.write("// 重新生成：python3 resource/proto/proto_to_lua.py（Windows: register_sol.bat）\n")
        f.write("// ============================================================================\n")
        f.write("module;\n\n")
        for head_file in header_files:
            # include 根为 cpp_services/protobuf（gb_proto 的 PUBLIC include）。
            f.write(f'#include "{head_file}"\n')
        f.write("\n#include <cstdint>\n")
        f.write("#include <memory>\n")
        f.write("#include <string>\n")
        f.write("\n#include <sol/sol.hpp>\n")
        f.write("#include <google/protobuf/message.h>\n")
        f.write("\nmodule gb.assembly.script;\n")
        f.write("import gb.script.core;\n\n")
        f.write("void register_proto_msg(std::shared_ptr<Script>& scriptPtr)\n{\n")
        for chunk in sol2_code:
            f.write(chunk)
        f.write("}\n")

    print(f"[proto_to_lua] generated {OUTPUT_FILE.relative_to(REPO_ROOT)} "
          f"({len(file_descs)} proto files, {len(sol2_code)} messages)")


if __name__ == "__main__":
    main()
