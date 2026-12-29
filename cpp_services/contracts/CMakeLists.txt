# ============================================================================
# cpp_services/contracts — 契约/协议层（非基础能力库，随业务协议频繁演进）
#
# 归属（S10 起由模块声明自动发现，不再手列文件）：
#   app_types / message_catalog / nats_subject / runtime_config + contracts.cppm
#   （model 统一落在 gb.contracts 模块下；message_ids 等易变契约见 contracts 模块导出）
#
# 依赖方向：contracts → gb_base（仅 ConfigLoader / Singleton）；
# gb_base 不得反向依赖本层。
# ============================================================================
gb_add_library(gb_contracts MODULE_PREFIX gb.contracts)

target_link_libraries(gb_contracts PUBLIC gb_base)
