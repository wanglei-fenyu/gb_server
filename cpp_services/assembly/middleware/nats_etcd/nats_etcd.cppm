// ============================================================================
// gb.assembly.middleware : nats_etcd — register_nats 与 register_etcd 注册入口
// ============================================================================
module;
#include <source_location>
#include <memory>

export module gb.assembly.middleware : nats_etcd;
import gb.base.define;
import gb.base.log;
import gb.middleware.redis;
import gb.net.io;
import gb.runtime.worker;
import gb.script.core;
export {
void register_nats(std::shared_ptr<Script>& scriptPtr);
void register_etcd(std::shared_ptr<Script>& scriptPtr);
} // export
