#include "gb_base_prelude.h"
import gb.base.buffer;

#pragma once
#include <sol/sol.hpp>
#include <google/protobuf/message.h>

void OnScriptError(sol::error&& err);
class Script : public sol::state
{
public:
	Script() = default;
public:
    std::string ProtoEncodeToString(const char* proto, sol::table& tbl);
    gb::ReadBufferPtr ProtoEncode(const char* proto, sol::table& tbl);
    sol::table ProtoDecode(const char* proto, std::string_view data);
    sol::table ProtoDecode(const char* proto, const gb::ReadBufferPtr& buffer);
public:
	void Load(std::string filename);
	/// 从内存内容加载并执行一个 chunk（$chunk_name$ 用于错误定位如 @script/main.lua）。
	/// 失败返回 false 并把 Lua 错误信息写入 err。
	bool LoadFromMemory(const std::string& chunk_name, const std::string& content, std::string& err);
public:
	sol::table ProtobufTransTable(const google::protobuf::Message&& msg);
	google::protobuf::Message* TableTransProtobuf(const char* protoName,sol::table& table);
	void StackDump();

private:
	void PrintTable(lua_State* pState, int index);

};

