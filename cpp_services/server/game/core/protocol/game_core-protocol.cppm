// ============================================================================
// gb.server.game.core : protocol — 登录协议 ↔ 纯结构转换与请求构造
// ============================================================================
module;
#include <string>
#include <vector>
class PlayerLoginReq;
class PlayerLoginResp;
class PlayerLoadResp;
class ClientMessage;
class EchoMessage;
class RouteRequest;

export module gb.server.game.core : protocol;
import gb.middleware.etcd;
import :state;
import :login;
export {
// ============================================================================
// server/game/core/protocol/game_core-protocol.cppm — game 服务的「协议视图」转换层（纯逻辑）
//
// 职责单一：线上 protobuf 消息 ↔ 业务纯结构 / 内存状态 / etcd 发现结果。
// 不含 NATS、不含 TCP、不含线程与全局单例，因此可被单测直接链接。
//
// 分层位置：
//   game_state       纯内存状态（PlayerTable / GateSelector）
//   game_login      业务编排（纯结构 + 依赖注入）
//   game_protocol    protobuf ↔ 纯结构（本文件）
//   *_handlers       IO 适配层（NATS / TCP，尽量薄）
// ============================================================================


// protobuf 生成类位于全局命名空间（见 cpp_services/protobuf/msg.pb.h），此处只做前向声明，
// 避免把重型生成头扩散到所有 include 方；实现文件与单测自行包含。

namespace gb::game
{

// ---- 登录协议 ↔ 纯结构 ----
LoginRequest     ToLoginRequest(const PlayerLoginReq& req);
void             FromLoginReply(PlayerLoginResp& resp, const LoginReply& reply);
PlayerLoadData   ToPlayerLoadData(const PlayerLoadResp& data);

// ---- 纯结构 → 内存状态 / 协议 ----
GamePlayer      BuildGamePlayer(const LoginRequest&  req,
                                int                 group,
                                int                 game_instance,
                                const std::string&  gate_addr,
                                const PlayerLoadData& data);
RouteRequest    BuildRouteRequest(const GamePlayer& p, const std::string& subject);
EchoMessage     BuildEcho(const ClientMessage& msg);

// ---- 发现结果 / subject ----
std::vector<std::string> GatewayAddrs(const std::vector<gb::ServiceInstance>& gateways);
std::string PlayerLoginSubject(int group, int instance);

} // namespace gb::game
} // export
