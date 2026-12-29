// ============================================================================
// gb.assembly.script — 头文件合并模块（S7）
// 源：common/script/register_script.h
// ============================================================================
module;
#include <memory>

export module gb.assembly.script;
export import gb.script.core;
export {
/// 注册全部 C++→Lua 绑定（log/msgpack/proto/net/rpc/中间件/timer/http）。
/// 由 gb_assembly 在启动时通过 gb::SetLuaBindingsRegistrar 注入，Worker 初始化 Lua 时调用。
void RegisterLuaBindings(std::shared_ptr<Script>& scriptPtr);

void register_proto_msg(std::shared_ptr<Script>& scriptPtr);
void register_timer(std::shared_ptr<Script>& scriptPtr);

} // export
