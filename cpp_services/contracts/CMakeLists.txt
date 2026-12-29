# ============================================================================
# cpp_services/contracts — 契约/协议层（非基础能力库，随业务协议频繁演进）
#
# 归属：
#   - app_types.*        进程类型 APP_TYPE 枚举与端口表访问
#   - message_catalog.*  消息编号清单（resource/config/message_ids.yml 的 C++ 视图）
#   - message_type.h     消息编号枚举（协议常量，允许业务侧直接引用）
#   - nats_subject.*     NATS subject 命名规范
#   - runtime_config.*   config.yml 结构段契约（service_types / worker / thread_pool ...）
#
# 依赖方向：contracts → gb_base（仅 ConfigLoader / Singleton）；
# gb_base 不得反向依赖本层。
# ============================================================================
gb_add_library(gb_contracts
    app_types.cpp
    message_catalog.cpp
    nats_subject.cpp
    runtime_config.cpp
    CXX_MODULES
    contracts.cppm
)

target_link_libraries(gb_contracts PUBLIC gb_base)
