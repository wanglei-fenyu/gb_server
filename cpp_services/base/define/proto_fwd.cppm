// ============================================================================
// gb.base.proto_fwd — google::protobuf::Message 前向声明模块
//
// 接口单元需要在导出签名中提及 protobuf 类型、但接口 GMF 不能包含
// <google/protobuf/message.h>（MSVC 19.52 C1001）；若各模块各自在模块 purview
// 内声明前向类型，Clang 会报“同一类型被附着到多个模块”（declaration attached
// to named module cannot be attached to other modules）。因此统一由本模块持有
// 该前向声明，其他模块 export import 本模块即可；完整定义仍由消费方文本包含
// <google/protobuf/message.h> 提供（全局模块）。
// ============================================================================
export module gb.base.proto_fwd;

export namespace google::protobuf { class Message; }
