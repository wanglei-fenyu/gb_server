#pragma once
// 配置值解析：支持从环境变量或密钥文件注入敏感配置，避免口令/token 明文入库。
//
// 支持的写法：
//   env:NAME        → 读取环境变量 NAME（非空）
//   file:PATH       → 读取文件内容（去掉末尾 CR/LF，非空）
//   其他            → 字面量（去掉首尾空白）
//
// 例如 server_config.xml：
//   <password>env:GB_PG_PASSWORD</password>
//   <password>file:/run/secrets/pg_password</password>
#include <string>
#include <string_view>

namespace gb::config
{

/// 解析普通配置值（允许字面量为空；env:/file: 解析失败或为空返回 false）。
bool ResolveValue(std::string_view raw, std::string& out, std::string& err);

/// 解析密钥类配置值（密码、token 等）：在 ResolveValue 基础上，结果为空也视为失败。
bool ResolveSecret(std::string_view raw, std::string& out, std::string& err);

} // namespace gb::config
