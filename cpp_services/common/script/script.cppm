// ============================================================================
// gb.script.core — gb_script 模块（S5，接口单元 script/script.cppm）
// 源：script/lua_log_source.h, script/lua_pb_parse.h, script/lua_sandbox.h, script/script.h
// ============================================================================
module;
#include <string>
#include <lua.hpp>
#include <sol/sol.hpp>
#include <string>
#include <sol/sol.hpp>

export module gb.script.core;
export namespace google::protobuf { class Message; }
export import gb.base.buffer;
export {
struct lua_State;

namespace gb
{

/// Lua 日志调用点的来源信息。file 为脚本路径（已去掉 Lua 的 @ / = 来源标记、
/// 统一为正斜杠），取不到时为空且 line 为 0。
struct LuaLogSource
{
    std::string file;
    int         line = 0;
};

/// 取 Lua 调用栈上第 level 层的位置：0 = 当前 C 函数，1 = 调用该 C 函数的 Lua 帧。
///
/// 刻意使用 Lua 核心 API lua_getstack / lua_getinfo，而不是 debug.getinfo：
/// 生产沙箱（lua.debug=false）会把 debug 标准库置 nil，但核心 API 始终可用。
LuaLogSource LuaLogSourceAt(lua_State* L, int level = 1);

} // namespace gb

void protobuf_new_table(lua_State* L, const google::protobuf::Message* msg);
int lua_to_protobuf(lua_State* L);
void fill_lua_table(lua_State* L, int idx, google::protobuf::Message* msg);
void traverse_message(const google::protobuf::Message* msg);
google::protobuf::Message* create_message(const char* type_name);

// Lua 运行环境沙箱：按运行模式打开标准库并封堵逃逸入口。
//
//   - 生产（debug=false）：只开 base/string/table/math/bit32/coroutine/utf8 与受控 os/package；
//     关闭 io/ffi/debug/jit，禁用 load/loadstring/loadfile/dofile/string.dump，
//     os 仅保留 time/clock/date，require 只允许加载脚本根目录下的 .lua 模块。
//   - 开发/测试（debug=true 或兼容模式）：保持原有全量标准库与 package 搜索路径，
//     便于 LuaPanda 调试与既有 Lua 测试脚本（dofile/debug.traceback 等）。


namespace gb::lua_sandbox
{

/// 测试兼容模式：打开时按旧行为开放全部标准库（供 gb_tests Lua 套件使用）。
void SetTestCompat(bool enabled);
bool TestCompat();

/// 打开标准库。debug 或测试兼容模式下保持旧的全量库行为。
void OpenLibraries(sol::state& lua, bool debug_mode);

/// 严格模式下的 require 约束：package.path 限定在脚本根目录，剥离 C 加载器，
/// 包装 require 拒绝越界/非法模块名。必须在 OpenLibraries(debug=false) 之后调用。
bool ConfigureRequire(sol::state& lua, const std::string& script_root, std::string& err);

/// 模块名是否安全（仅允许 [A-Za-z0-9_.-/]，禁止 ..、绝对路径、盘符与反斜杠）。
bool IsSafeModuleName(std::string_view name);

} // namespace gb::lua_sandbox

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
} // export
