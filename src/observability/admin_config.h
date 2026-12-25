#pragma once
// 运维管理面（admin HTTP）配置加载与校验。
//
// config.yml 约定：
//   admin:
//     token: "${GB_ADMIN_TOKEN}"     # 值来自 .env；也支持 file:PATH 的 secrets 通道
//   port_stride: 100
//   port_bases: { admin: 30000 }
//   service_types:
//     8: { name: login, kinds: [tcp, admin] }
//   instances:
//     login: [1]    # 端口 = 30000 + type_slot(8)*100 + (1 - 1) = 30300
//
// service_types.kinds 未声明 admin（或 port_bases 未配 admin）时功能关闭（enabled=false，不算错误）。
#include <cstdint>
#include <string>

namespace gb::ops
{

struct AdminEndpointConfig
{
    bool        enabled = false;
    std::string ip;
    uint16_t    port  = 0;
    std::string token; ///< 已解析的明文 token（仅内存持有，日志中禁止输出）
};

/// 从统一 ConfigLoader 读取并校验 admin 配置；失败返回 false 并把原因写入 err
///（同时记录错误日志）。app_type 为 APP_TYPE 的数值（int），避免 observability
/// 层反向依赖 app/types.h。
bool LoadAdminConfig(int app_type,
                     AdminEndpointConfig& out,
                     std::string& err);

} // namespace gb::ops
