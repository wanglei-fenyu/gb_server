// ============================================================================
// 由 resource/proto/proto_to_lua.py 生成，请勿手工编辑。
// 重新生成：python3 resource/proto/proto_to_lua.py（Windows: register_sol.bat）
// ============================================================================
module;

#include "auth/auth.pb.h"
#include "common/common.pb.h"
#include "game/game_client.pb.h"
#include "player/player_data.pb.h"
#include "player/player_login.pb.h"
#include "player/player_offline.pb.h"
#include "route/route.pb.h"
#include "scene/scene.pb.h"
#include "session/session.pb.h"
#include "sidecar/messaging.pb.h"

#include <cstdint>
#include <memory>
#include <string>

#include <sol/sol.hpp>
#include <google/protobuf/message.h>

module gb.assembly.script;
import gb.script.core;

void register_proto_msg(std::shared_ptr<Script>& scriptPtr)
{
scriptPtr->new_usertype<RegisterReq>("RegisterReq"
	,sol::base_classes
	,sol::bases<google::protobuf::Message>()
	,sol::call_constructor
	,[](google::protobuf::Message* o)->RegisterReq*{ return static_cast<RegisterReq*>(o); }
	,"clear_username",&RegisterReq::clear_username
	,"username",&RegisterReq::username
	,"set_username",[](RegisterReq& o, const char* str)->void { o.set_username(str); }
	,"clear_password",&RegisterReq::clear_password
	,"password",&RegisterReq::password
	,"set_password",[](RegisterReq& o, const char* str)->void { o.set_password(str); }
	);

scriptPtr->new_usertype<RegisterResp>("RegisterResp"
	,sol::base_classes
	,sol::bases<google::protobuf::Message>()
	,sol::call_constructor
	,[](google::protobuf::Message* o)->RegisterResp*{ return static_cast<RegisterResp*>(o); }
	,"clear_code",&RegisterResp::clear_code
	,"code",&RegisterResp::code
	,"set_code",&RegisterResp::set_code
	,"clear_message",&RegisterResp::clear_message
	,"message",&RegisterResp::message
	,"set_message",[](RegisterResp& o, const char* str)->void { o.set_message(str); }
	,"clear_player_id",&RegisterResp::clear_player_id
	,"player_id",&RegisterResp::player_id
	,"set_player_id",&RegisterResp::set_player_id
	);

scriptPtr->new_usertype<LoginReq>("LoginReq"
	,sol::base_classes
	,sol::bases<google::protobuf::Message>()
	,sol::call_constructor
	,[](google::protobuf::Message* o)->LoginReq*{ return static_cast<LoginReq*>(o); }
	,"clear_username",&LoginReq::clear_username
	,"username",&LoginReq::username
	,"set_username",[](LoginReq& o, const char* str)->void { o.set_username(str); }
	,"clear_password",&LoginReq::clear_password
	,"password",&LoginReq::password
	,"set_password",[](LoginReq& o, const char* str)->void { o.set_password(str); }
	);

scriptPtr->new_usertype<LoginResp>("LoginResp"
	,sol::base_classes
	,sol::bases<google::protobuf::Message>()
	,sol::call_constructor
	,[](google::protobuf::Message* o)->LoginResp*{ return static_cast<LoginResp*>(o); }
	,"clear_code",&LoginResp::clear_code
	,"code",&LoginResp::code
	,"set_code",&LoginResp::set_code
	,"clear_message",&LoginResp::clear_message
	,"message",&LoginResp::message
	,"set_message",[](LoginResp& o, const char* str)->void { o.set_message(str); }
	,"clear_player_id",&LoginResp::clear_player_id
	,"player_id",&LoginResp::player_id
	,"set_player_id",&LoginResp::set_player_id
	,"clear_token",&LoginResp::clear_token
	,"token",&LoginResp::token
	,"set_token",[](LoginResp& o, const char* str)->void { o.set_token(str); }
	);

scriptPtr->new_usertype<PlayerLoadReq>("PlayerLoadReq"
	,sol::base_classes
	,sol::bases<google::protobuf::Message>()
	,sol::call_constructor
	,[](google::protobuf::Message* o)->PlayerLoadReq*{ return static_cast<PlayerLoadReq*>(o); }
	,"clear_player_id",&PlayerLoadReq::clear_player_id
	,"player_id",&PlayerLoadReq::player_id
	,"set_player_id",&PlayerLoadReq::set_player_id
	,"clear_username",&PlayerLoadReq::clear_username
	,"username",&PlayerLoadReq::username
	,"set_username",[](PlayerLoadReq& o, const char* str)->void { o.set_username(str); }
	);

scriptPtr->new_usertype<PlayerLoadResp>("PlayerLoadResp"
	,sol::base_classes
	,sol::bases<google::protobuf::Message>()
	,sol::call_constructor
	,[](google::protobuf::Message* o)->PlayerLoadResp*{ return static_cast<PlayerLoadResp*>(o); }
	,"clear_code",&PlayerLoadResp::clear_code
	,"code",&PlayerLoadResp::code
	,"set_code",&PlayerLoadResp::set_code
	,"clear_player_id",&PlayerLoadResp::clear_player_id
	,"player_id",&PlayerLoadResp::player_id
	,"set_player_id",&PlayerLoadResp::set_player_id
	,"clear_username",&PlayerLoadResp::clear_username
	,"username",&PlayerLoadResp::username
	,"set_username",[](PlayerLoadResp& o, const char* str)->void { o.set_username(str); }
	,"clear_level",&PlayerLoadResp::clear_level
	,"level",&PlayerLoadResp::level
	,"set_level",&PlayerLoadResp::set_level
	,"clear_exp",&PlayerLoadResp::clear_exp
	,"exp",&PlayerLoadResp::exp
	,"set_exp",&PlayerLoadResp::set_exp
	);

scriptPtr->new_usertype<TestMsg>("TestMsg"
	,sol::base_classes
	,sol::bases<google::protobuf::Message>()
	,sol::call_constructor
	,[](google::protobuf::Message* o)->TestMsg*{ return static_cast<TestMsg*>(o); }
	,"clear_msg",&TestMsg::clear_msg
	,"msg",&TestMsg::msg
	,"set_msg",[](TestMsg& o, const char* str)->void { o.set_msg(str); }
	,"clear_index",&TestMsg::clear_index
	,"index",&TestMsg::index
	,"set_index",&TestMsg::set_index
	,"person_size",&TestMsg::person_size
	,"clear_person",&TestMsg::clear_person
	,"add_person",[](TestMsg& o, int index, const char* str)->void { o.add_person(str); }
	,"person",[](const TestMsg& o, int index)->const std::string& { return o.person(index); }
	);

scriptPtr->new_usertype<Ping>("Ping"
	,sol::base_classes
	,sol::bases<google::protobuf::Message>()
	,sol::call_constructor
	,[](google::protobuf::Message* o)->Ping*{ return static_cast<Ping*>(o); }
	,"clear_timestamp_ms",&Ping::clear_timestamp_ms
	,"timestamp_ms",&Ping::timestamp_ms
	,"set_timestamp_ms",&Ping::set_timestamp_ms
	);

scriptPtr->new_usertype<Pong>("Pong"
	,sol::base_classes
	,sol::bases<google::protobuf::Message>()
	,sol::call_constructor
	,[](google::protobuf::Message* o)->Pong*{ return static_cast<Pong*>(o); }
	,"clear_timestamp_ms",&Pong::clear_timestamp_ms
	,"timestamp_ms",&Pong::timestamp_ms
	,"set_timestamp_ms",&Pong::set_timestamp_ms
	);

scriptPtr->new_usertype<ClientMessage>("ClientMessage"
	,sol::base_classes
	,sol::bases<google::protobuf::Message>()
	,sol::call_constructor
	,[](google::protobuf::Message* o)->ClientMessage*{ return static_cast<ClientMessage*>(o); }
	,"clear_player_id",&ClientMessage::clear_player_id
	,"player_id",&ClientMessage::player_id
	,"set_player_id",&ClientMessage::set_player_id
	,"clear_payload",&ClientMessage::clear_payload
	,"payload",&ClientMessage::payload
	,"set_payload",[](ClientMessage& o, const char* str)->void { o.set_payload(str); }
	,"clear_sequence",&ClientMessage::clear_sequence
	,"sequence",&ClientMessage::sequence
	,"set_sequence",&ClientMessage::set_sequence
	,"clear_token",&ClientMessage::clear_token
	,"token",&ClientMessage::token
	,"set_token",[](ClientMessage& o, const char* str)->void { o.set_token(str); }
	);

scriptPtr->new_usertype<EchoMessage>("EchoMessage"
	,sol::base_classes
	,sol::bases<google::protobuf::Message>()
	,sol::call_constructor
	,[](google::protobuf::Message* o)->EchoMessage*{ return static_cast<EchoMessage*>(o); }
	,"clear_player_id",&EchoMessage::clear_player_id
	,"player_id",&EchoMessage::player_id
	,"set_player_id",&EchoMessage::set_player_id
	,"clear_payload",&EchoMessage::clear_payload
	,"payload",&EchoMessage::payload
	,"set_payload",[](EchoMessage& o, const char* str)->void { o.set_payload(str); }
	,"clear_sequence",&EchoMessage::clear_sequence
	,"sequence",&EchoMessage::sequence
	,"set_sequence",&EchoMessage::set_sequence
	);

scriptPtr->new_usertype<PlayerDataGetReq>("PlayerDataGetReq"
	,sol::base_classes
	,sol::bases<google::protobuf::Message>()
	,sol::call_constructor
	,[](google::protobuf::Message* o)->PlayerDataGetReq*{ return static_cast<PlayerDataGetReq*>(o); }
	,"clear_player_id",&PlayerDataGetReq::clear_player_id
	,"player_id",&PlayerDataGetReq::player_id
	,"set_player_id",&PlayerDataGetReq::set_player_id
	,"clear_sequence",&PlayerDataGetReq::clear_sequence
	,"sequence",&PlayerDataGetReq::sequence
	,"set_sequence",&PlayerDataGetReq::set_sequence
	,"clear_token",&PlayerDataGetReq::clear_token
	,"token",&PlayerDataGetReq::token
	,"set_token",[](PlayerDataGetReq& o, const char* str)->void { o.set_token(str); }
	);

scriptPtr->new_usertype<PlayerDataGetResp>("PlayerDataGetResp"
	,sol::base_classes
	,sol::bases<google::protobuf::Message>()
	,sol::call_constructor
	,[](google::protobuf::Message* o)->PlayerDataGetResp*{ return static_cast<PlayerDataGetResp*>(o); }
	,"clear_code",&PlayerDataGetResp::clear_code
	,"code",&PlayerDataGetResp::code
	,"set_code",&PlayerDataGetResp::set_code
	,"clear_message",&PlayerDataGetResp::clear_message
	,"message",&PlayerDataGetResp::message
	,"set_message",[](PlayerDataGetResp& o, const char* str)->void { o.set_message(str); }
	,"clear_player_id",&PlayerDataGetResp::clear_player_id
	,"player_id",&PlayerDataGetResp::player_id
	,"set_player_id",&PlayerDataGetResp::set_player_id
	,"clear_sequence",&PlayerDataGetResp::clear_sequence
	,"sequence",&PlayerDataGetResp::sequence
	,"set_sequence",&PlayerDataGetResp::set_sequence
	,"clear_exists",&PlayerDataGetResp::clear_exists
	,"exists",&PlayerDataGetResp::exists
	,"set_exists",&PlayerDataGetResp::set_exists
	,"clear_level",&PlayerDataGetResp::clear_level
	,"level",&PlayerDataGetResp::level
	,"set_level",&PlayerDataGetResp::set_level
	,"clear_exp",&PlayerDataGetResp::clear_exp
	,"exp",&PlayerDataGetResp::exp
	,"set_exp",&PlayerDataGetResp::set_exp
	);

scriptPtr->new_usertype<PlayerDataSetReq>("PlayerDataSetReq"
	,sol::base_classes
	,sol::bases<google::protobuf::Message>()
	,sol::call_constructor
	,[](google::protobuf::Message* o)->PlayerDataSetReq*{ return static_cast<PlayerDataSetReq*>(o); }
	,"clear_player_id",&PlayerDataSetReq::clear_player_id
	,"player_id",&PlayerDataSetReq::player_id
	,"set_player_id",&PlayerDataSetReq::set_player_id
	,"clear_sequence",&PlayerDataSetReq::clear_sequence
	,"sequence",&PlayerDataSetReq::sequence
	,"set_sequence",&PlayerDataSetReq::set_sequence
	,"clear_level",&PlayerDataSetReq::clear_level
	,"level",&PlayerDataSetReq::level
	,"set_level",&PlayerDataSetReq::set_level
	,"clear_exp",&PlayerDataSetReq::clear_exp
	,"exp",&PlayerDataSetReq::exp
	,"set_exp",&PlayerDataSetReq::set_exp
	,"clear_token",&PlayerDataSetReq::clear_token
	,"token",&PlayerDataSetReq::token
	,"set_token",[](PlayerDataSetReq& o, const char* str)->void { o.set_token(str); }
	);

scriptPtr->new_usertype<PlayerDataSetResp>("PlayerDataSetResp"
	,sol::base_classes
	,sol::bases<google::protobuf::Message>()
	,sol::call_constructor
	,[](google::protobuf::Message* o)->PlayerDataSetResp*{ return static_cast<PlayerDataSetResp*>(o); }
	,"clear_code",&PlayerDataSetResp::clear_code
	,"code",&PlayerDataSetResp::code
	,"set_code",&PlayerDataSetResp::set_code
	,"clear_message",&PlayerDataSetResp::clear_message
	,"message",&PlayerDataSetResp::message
	,"set_message",[](PlayerDataSetResp& o, const char* str)->void { o.set_message(str); }
	,"clear_player_id",&PlayerDataSetResp::clear_player_id
	,"player_id",&PlayerDataSetResp::player_id
	,"set_player_id",&PlayerDataSetResp::set_player_id
	,"clear_sequence",&PlayerDataSetResp::clear_sequence
	,"sequence",&PlayerDataSetResp::sequence
	,"set_sequence",&PlayerDataSetResp::set_sequence
	,"clear_level",&PlayerDataSetResp::clear_level
	,"level",&PlayerDataSetResp::level
	,"set_level",&PlayerDataSetResp::set_level
	,"clear_exp",&PlayerDataSetResp::clear_exp
	,"exp",&PlayerDataSetResp::exp
	,"set_exp",&PlayerDataSetResp::set_exp
	,"clear_created",&PlayerDataSetResp::clear_created
	,"created",&PlayerDataSetResp::created
	,"set_created",&PlayerDataSetResp::set_created
	);

scriptPtr->new_usertype<PlayerLoginReq>("PlayerLoginReq"
	,sol::base_classes
	,sol::bases<google::protobuf::Message>()
	,sol::call_constructor
	,[](google::protobuf::Message* o)->PlayerLoginReq*{ return static_cast<PlayerLoginReq*>(o); }
	,"clear_player_id",&PlayerLoginReq::clear_player_id
	,"player_id",&PlayerLoginReq::player_id
	,"set_player_id",&PlayerLoginReq::set_player_id
	,"clear_username",&PlayerLoginReq::clear_username
	,"username",&PlayerLoginReq::username
	,"set_username",[](PlayerLoginReq& o, const char* str)->void { o.set_username(str); }
	,"clear_token",&PlayerLoginReq::clear_token
	,"token",&PlayerLoginReq::token
	,"set_token",[](PlayerLoginReq& o, const char* str)->void { o.set_token(str); }
	,"clear_epoch",&PlayerLoginReq::clear_epoch
	,"epoch",&PlayerLoginReq::epoch
	,"set_epoch",&PlayerLoginReq::set_epoch
	);

scriptPtr->new_usertype<PlayerLoginResp>("PlayerLoginResp"
	,sol::base_classes
	,sol::bases<google::protobuf::Message>()
	,sol::call_constructor
	,[](google::protobuf::Message* o)->PlayerLoginResp*{ return static_cast<PlayerLoginResp*>(o); }
	,"clear_code",&PlayerLoginResp::clear_code
	,"code",&PlayerLoginResp::code
	,"set_code",&PlayerLoginResp::set_code
	,"clear_message",&PlayerLoginResp::clear_message
	,"message",&PlayerLoginResp::message
	,"set_message",[](PlayerLoginResp& o, const char* str)->void { o.set_message(str); }
	,"clear_player_id",&PlayerLoginResp::clear_player_id
	,"player_id",&PlayerLoginResp::player_id
	,"set_player_id",&PlayerLoginResp::set_player_id
	,"clear_gate_addr",&PlayerLoginResp::clear_gate_addr
	,"gate_addr",&PlayerLoginResp::gate_addr
	,"set_gate_addr",[](PlayerLoginResp& o, const char* str)->void { o.set_gate_addr(str); }
	,"clear_group",&PlayerLoginResp::clear_group
	,"group",&PlayerLoginResp::group
	,"set_group",&PlayerLoginResp::set_group
	,"clear_game_instance",&PlayerLoginResp::clear_game_instance
	,"game_instance",&PlayerLoginResp::game_instance
	,"set_game_instance",&PlayerLoginResp::set_game_instance
	,"clear_epoch",&PlayerLoginResp::clear_epoch
	,"epoch",&PlayerLoginResp::epoch
	,"set_epoch",&PlayerLoginResp::set_epoch
	);

scriptPtr->new_usertype<PlayerOfflineNotify>("PlayerOfflineNotify"
	,sol::base_classes
	,sol::bases<google::protobuf::Message>()
	,sol::call_constructor
	,[](google::protobuf::Message* o)->PlayerOfflineNotify*{ return static_cast<PlayerOfflineNotify*>(o); }
	,"clear_player_id",&PlayerOfflineNotify::clear_player_id
	,"player_id",&PlayerOfflineNotify::player_id
	,"set_player_id",&PlayerOfflineNotify::set_player_id
	,"clear_group",&PlayerOfflineNotify::clear_group
	,"group",&PlayerOfflineNotify::group
	,"set_group",&PlayerOfflineNotify::set_group
	,"clear_game_instance",&PlayerOfflineNotify::clear_game_instance
	,"game_instance",&PlayerOfflineNotify::game_instance
	,"set_game_instance",&PlayerOfflineNotify::set_game_instance
	,"clear_gate_instance",&PlayerOfflineNotify::clear_gate_instance
	,"gate_instance",&PlayerOfflineNotify::gate_instance
	,"set_gate_instance",&PlayerOfflineNotify::set_gate_instance
	,"clear_epoch",&PlayerOfflineNotify::clear_epoch
	,"epoch",&PlayerOfflineNotify::epoch
	,"set_epoch",&PlayerOfflineNotify::set_epoch
	,"clear_reason",&PlayerOfflineNotify::clear_reason
	,"reason",&PlayerOfflineNotify::reason
	,"set_reason",[](PlayerOfflineNotify& o, const char* str)->void { o.set_reason(str); }
	);

scriptPtr->new_usertype<RouteRequest>("RouteRequest"
	,sol::base_classes
	,sol::bases<google::protobuf::Message>()
	,sol::call_constructor
	,[](google::protobuf::Message* o)->RouteRequest*{ return static_cast<RouteRequest*>(o); }
	,"clear_player_id",&RouteRequest::clear_player_id
	,"player_id",&RouteRequest::player_id
	,"set_player_id",&RouteRequest::set_player_id
	,"clear_username",&RouteRequest::clear_username
	,"username",&RouteRequest::username
	,"set_username",[](RouteRequest& o, const char* str)->void { o.set_username(str); }
	,"clear_group",&RouteRequest::clear_group
	,"group",&RouteRequest::group
	,"set_group",&RouteRequest::set_group
	,"clear_game_instance",&RouteRequest::clear_game_instance
	,"game_instance",&RouteRequest::game_instance
	,"set_game_instance",&RouteRequest::set_game_instance
	,"clear_gate_addr",&RouteRequest::clear_gate_addr
	,"gate_addr",&RouteRequest::gate_addr
	,"set_gate_addr",[](RouteRequest& o, const char* str)->void { o.set_gate_addr(str); }
	,"clear_epoch",&RouteRequest::clear_epoch
	,"epoch",&RouteRequest::epoch
	,"set_epoch",&RouteRequest::set_epoch
	,"clear_subject",&RouteRequest::clear_subject
	,"subject",&RouteRequest::subject
	,"set_subject",[](RouteRequest& o, const char* str)->void { o.set_subject(str); }
	,"clear_exclude_game_instance",&RouteRequest::clear_exclude_game_instance
	,"exclude_game_instance",&RouteRequest::exclude_game_instance
	,"set_exclude_game_instance",&RouteRequest::set_exclude_game_instance
	);

scriptPtr->new_usertype<RouteReply>("RouteReply"
	,sol::base_classes
	,sol::bases<google::protobuf::Message>()
	,sol::call_constructor
	,[](google::protobuf::Message* o)->RouteReply*{ return static_cast<RouteReply*>(o); }
	,"clear_code",&RouteReply::clear_code
	,"code",&RouteReply::code
	,"set_code",&RouteReply::set_code
	,"clear_message",&RouteReply::clear_message
	,"message",&RouteReply::message
	,"set_message",[](RouteReply& o, const char* str)->void { o.set_message(str); }
	,"clear_player_id",&RouteReply::clear_player_id
	,"player_id",&RouteReply::player_id
	,"set_player_id",&RouteReply::set_player_id
	,"clear_group",&RouteReply::clear_group
	,"group",&RouteReply::group
	,"set_group",&RouteReply::set_group
	,"clear_game_instance",&RouteReply::clear_game_instance
	,"game_instance",&RouteReply::game_instance
	,"set_game_instance",&RouteReply::set_game_instance
	,"clear_gate_addr",&RouteReply::clear_gate_addr
	,"gate_addr",&RouteReply::gate_addr
	,"set_gate_addr",[](RouteReply& o, const char* str)->void { o.set_gate_addr(str); }
	,"clear_epoch",&RouteReply::clear_epoch
	,"epoch",&RouteReply::epoch
	,"set_epoch",&RouteReply::set_epoch
	,"clear_subject",&RouteReply::clear_subject
	,"subject",&RouteReply::subject
	,"set_subject",[](RouteReply& o, const char* str)->void { o.set_subject(str); }
	);

scriptPtr->new_usertype<EnterSceneReq>("EnterSceneReq"
	,sol::base_classes
	,sol::bases<google::protobuf::Message>()
	,sol::call_constructor
	,[](google::protobuf::Message* o)->EnterSceneReq*{ return static_cast<EnterSceneReq*>(o); }
	,"clear_player_id",&EnterSceneReq::clear_player_id
	,"player_id",&EnterSceneReq::player_id
	,"set_player_id",&EnterSceneReq::set_player_id
	,"clear_slice_id",&EnterSceneReq::clear_slice_id
	,"slice_id",&EnterSceneReq::slice_id
	,"set_slice_id",&EnterSceneReq::set_slice_id
	,"clear_slice_type",&EnterSceneReq::clear_slice_type
	,"slice_type",&EnterSceneReq::slice_type
	,"set_slice_type",&EnterSceneReq::set_slice_type
	,"clear_sequence",&EnterSceneReq::clear_sequence
	,"sequence",&EnterSceneReq::sequence
	,"set_sequence",&EnterSceneReq::set_sequence
	,"clear_token",&EnterSceneReq::clear_token
	,"token",&EnterSceneReq::token
	,"set_token",[](EnterSceneReq& o, const char* str)->void { o.set_token(str); }
	);

scriptPtr->new_usertype<EnterSceneResp>("EnterSceneResp"
	,sol::base_classes
	,sol::bases<google::protobuf::Message>()
	,sol::call_constructor
	,[](google::protobuf::Message* o)->EnterSceneResp*{ return static_cast<EnterSceneResp*>(o); }
	,"clear_code",&EnterSceneResp::clear_code
	,"code",&EnterSceneResp::code
	,"set_code",&EnterSceneResp::set_code
	,"clear_message",&EnterSceneResp::clear_message
	,"message",&EnterSceneResp::message
	,"set_message",[](EnterSceneResp& o, const char* str)->void { o.set_message(str); }
	,"clear_player_id",&EnterSceneResp::clear_player_id
	,"player_id",&EnterSceneResp::player_id
	,"set_player_id",&EnterSceneResp::set_player_id
	,"clear_slice_id",&EnterSceneResp::clear_slice_id
	,"slice_id",&EnterSceneResp::slice_id
	,"set_slice_id",&EnterSceneResp::set_slice_id
	,"clear_kcp_addr",&EnterSceneResp::clear_kcp_addr
	,"kcp_addr",&EnterSceneResp::kcp_addr
	,"set_kcp_addr",[](EnterSceneResp& o, const char* str)->void { o.set_kcp_addr(str); }
	,"clear_conv",&EnterSceneResp::clear_conv
	,"conv",&EnterSceneResp::conv
	,"set_conv",&EnterSceneResp::set_conv
	,"clear_token",&EnterSceneResp::clear_token
	,"token",&EnterSceneResp::token
	,"set_token",[](EnterSceneResp& o, const char* str)->void { o.set_token(str); }
	,"clear_epoch",&EnterSceneResp::clear_epoch
	,"epoch",&EnterSceneResp::epoch
	,"set_epoch",&EnterSceneResp::set_epoch
	,"clear_sequence",&EnterSceneResp::clear_sequence
	,"sequence",&EnterSceneResp::sequence
	,"set_sequence",&EnterSceneResp::set_sequence
	,"clear_scene_instance",&EnterSceneResp::clear_scene_instance
	,"scene_instance",&EnterSceneResp::scene_instance
	,"set_scene_instance",&EnterSceneResp::set_scene_instance
	);

scriptPtr->new_usertype<SliceResolveReq>("SliceResolveReq"
	,sol::base_classes
	,sol::bases<google::protobuf::Message>()
	,sol::call_constructor
	,[](google::protobuf::Message* o)->SliceResolveReq*{ return static_cast<SliceResolveReq*>(o); }
	,"clear_slice_id",&SliceResolveReq::clear_slice_id
	,"slice_id",&SliceResolveReq::slice_id
	,"set_slice_id",&SliceResolveReq::set_slice_id
	,"clear_scene_instance",&SliceResolveReq::clear_scene_instance
	,"scene_instance",&SliceResolveReq::scene_instance
	,"set_scene_instance",&SliceResolveReq::set_scene_instance
	,"clear_kcp_addr",&SliceResolveReq::clear_kcp_addr
	,"kcp_addr",&SliceResolveReq::kcp_addr
	,"set_kcp_addr",[](SliceResolveReq& o, const char* str)->void { o.set_kcp_addr(str); }
	,"clear_epoch",&SliceResolveReq::clear_epoch
	,"epoch",&SliceResolveReq::epoch
	,"set_epoch",&SliceResolveReq::set_epoch
	);

scriptPtr->new_usertype<SliceResolveResp>("SliceResolveResp"
	,sol::base_classes
	,sol::bases<google::protobuf::Message>()
	,sol::call_constructor
	,[](google::protobuf::Message* o)->SliceResolveResp*{ return static_cast<SliceResolveResp*>(o); }
	,"clear_code",&SliceResolveResp::clear_code
	,"code",&SliceResolveResp::code
	,"set_code",&SliceResolveResp::set_code
	,"clear_message",&SliceResolveResp::clear_message
	,"message",&SliceResolveResp::message
	,"set_message",[](SliceResolveResp& o, const char* str)->void { o.set_message(str); }
	,"clear_slice_id",&SliceResolveResp::clear_slice_id
	,"slice_id",&SliceResolveResp::slice_id
	,"set_slice_id",&SliceResolveResp::set_slice_id
	,"clear_scene_instance",&SliceResolveResp::clear_scene_instance
	,"scene_instance",&SliceResolveResp::scene_instance
	,"set_scene_instance",&SliceResolveResp::set_scene_instance
	,"clear_kcp_addr",&SliceResolveResp::clear_kcp_addr
	,"kcp_addr",&SliceResolveResp::kcp_addr
	,"set_kcp_addr",[](SliceResolveResp& o, const char* str)->void { o.set_kcp_addr(str); }
	,"clear_epoch",&SliceResolveResp::clear_epoch
	,"epoch",&SliceResolveResp::epoch
	,"set_epoch",&SliceResolveResp::set_epoch
	);

scriptPtr->new_usertype<ScenePresenceRequest>("ScenePresenceRequest"
	,sol::base_classes
	,sol::bases<google::protobuf::Message>()
	,sol::call_constructor
	,[](google::protobuf::Message* o)->ScenePresenceRequest*{ return static_cast<ScenePresenceRequest*>(o); }
	,"clear_player_id",&ScenePresenceRequest::clear_player_id
	,"player_id",&ScenePresenceRequest::player_id
	,"set_player_id",&ScenePresenceRequest::set_player_id
	,"clear_slice_id",&ScenePresenceRequest::clear_slice_id
	,"slice_id",&ScenePresenceRequest::slice_id
	,"set_slice_id",&ScenePresenceRequest::set_slice_id
	,"clear_scene_instance",&ScenePresenceRequest::clear_scene_instance
	,"scene_instance",&ScenePresenceRequest::scene_instance
	,"set_scene_instance",&ScenePresenceRequest::set_scene_instance
	,"clear_kcp_addr",&ScenePresenceRequest::clear_kcp_addr
	,"kcp_addr",&ScenePresenceRequest::kcp_addr
	,"set_kcp_addr",[](ScenePresenceRequest& o, const char* str)->void { o.set_kcp_addr(str); }
	);

scriptPtr->new_usertype<ScenePresenceReply>("ScenePresenceReply"
	,sol::base_classes
	,sol::bases<google::protobuf::Message>()
	,sol::call_constructor
	,[](google::protobuf::Message* o)->ScenePresenceReply*{ return static_cast<ScenePresenceReply*>(o); }
	,"clear_code",&ScenePresenceReply::clear_code
	,"code",&ScenePresenceReply::code
	,"set_code",&ScenePresenceReply::set_code
	,"clear_message",&ScenePresenceReply::clear_message
	,"message",&ScenePresenceReply::message
	,"set_message",[](ScenePresenceReply& o, const char* str)->void { o.set_message(str); }
	,"clear_player_id",&ScenePresenceReply::clear_player_id
	,"player_id",&ScenePresenceReply::player_id
	,"set_player_id",&ScenePresenceReply::set_player_id
	,"clear_slice_id",&ScenePresenceReply::clear_slice_id
	,"slice_id",&ScenePresenceReply::slice_id
	,"set_slice_id",&ScenePresenceReply::set_slice_id
	,"clear_scene_instance",&ScenePresenceReply::clear_scene_instance
	,"scene_instance",&ScenePresenceReply::scene_instance
	,"set_scene_instance",&ScenePresenceReply::set_scene_instance
	,"clear_kcp_addr",&ScenePresenceReply::clear_kcp_addr
	,"kcp_addr",&ScenePresenceReply::kcp_addr
	,"set_kcp_addr",[](ScenePresenceReply& o, const char* str)->void { o.set_kcp_addr(str); }
	);

scriptPtr->new_usertype<SceneClientMessage>("SceneClientMessage"
	,sol::base_classes
	,sol::bases<google::protobuf::Message>()
	,sol::call_constructor
	,[](google::protobuf::Message* o)->SceneClientMessage*{ return static_cast<SceneClientMessage*>(o); }
	,"clear_player_id",&SceneClientMessage::clear_player_id
	,"player_id",&SceneClientMessage::player_id
	,"set_player_id",&SceneClientMessage::set_player_id
	,"clear_scene_id",&SceneClientMessage::clear_scene_id
	,"scene_id",&SceneClientMessage::scene_id
	,"set_scene_id",&SceneClientMessage::set_scene_id
	,"clear_op",&SceneClientMessage::clear_op
	,"op",&SceneClientMessage::op
	,"set_op",&SceneClientMessage::set_op
	,"clear_payload",&SceneClientMessage::clear_payload
	,"payload",&SceneClientMessage::payload
	,"set_payload",[](SceneClientMessage& o, const char* str)->void { o.set_payload(str); }
	,"clear_sequence",&SceneClientMessage::clear_sequence
	,"sequence",&SceneClientMessage::sequence
	,"set_sequence",&SceneClientMessage::set_sequence
	,"clear_token",&SceneClientMessage::clear_token
	,"token",&SceneClientMessage::token
	,"set_token",[](SceneClientMessage& o, const char* str)->void { o.set_token(str); }
	);

scriptPtr->new_usertype<SceneReply>("SceneReply"
	,sol::base_classes
	,sol::bases<google::protobuf::Message>()
	,sol::call_constructor
	,[](google::protobuf::Message* o)->SceneReply*{ return static_cast<SceneReply*>(o); }
	,"clear_code",&SceneReply::clear_code
	,"code",&SceneReply::code
	,"set_code",&SceneReply::set_code
	,"clear_message",&SceneReply::clear_message
	,"message",&SceneReply::message
	,"set_message",[](SceneReply& o, const char* str)->void { o.set_message(str); }
	,"clear_player_id",&SceneReply::clear_player_id
	,"player_id",&SceneReply::player_id
	,"set_player_id",&SceneReply::set_player_id
	,"clear_scene_id",&SceneReply::clear_scene_id
	,"scene_id",&SceneReply::scene_id
	,"set_scene_id",&SceneReply::set_scene_id
	,"clear_op",&SceneReply::clear_op
	,"op",&SceneReply::op
	,"set_op",&SceneReply::set_op
	,"clear_payload",&SceneReply::clear_payload
	,"payload",&SceneReply::payload
	,"set_payload",[](SceneReply& o, const char* str)->void { o.set_payload(str); }
	,"clear_sequence",&SceneReply::clear_sequence
	,"sequence",&SceneReply::sequence
	,"set_sequence",&SceneReply::set_sequence
	);

scriptPtr->new_usertype<SessionVerifyReq>("SessionVerifyReq"
	,sol::base_classes
	,sol::bases<google::protobuf::Message>()
	,sol::call_constructor
	,[](google::protobuf::Message* o)->SessionVerifyReq*{ return static_cast<SessionVerifyReq*>(o); }
	,"clear_token",&SessionVerifyReq::clear_token
	,"token",&SessionVerifyReq::token
	,"set_token",[](SessionVerifyReq& o, const char* str)->void { o.set_token(str); }
	,"clear_player_id",&SessionVerifyReq::clear_player_id
	,"player_id",&SessionVerifyReq::player_id
	,"set_player_id",&SessionVerifyReq::set_player_id
	);

scriptPtr->new_usertype<SessionVerifyResp>("SessionVerifyResp"
	,sol::base_classes
	,sol::bases<google::protobuf::Message>()
	,sol::call_constructor
	,[](google::protobuf::Message* o)->SessionVerifyResp*{ return static_cast<SessionVerifyResp*>(o); }
	,"clear_code",&SessionVerifyResp::clear_code
	,"code",&SessionVerifyResp::code
	,"set_code",&SessionVerifyResp::set_code
	,"clear_message",&SessionVerifyResp::clear_message
	,"message",&SessionVerifyResp::message
	,"set_message",[](SessionVerifyResp& o, const char* str)->void { o.set_message(str); }
	,"clear_player_id",&SessionVerifyResp::clear_player_id
	,"player_id",&SessionVerifyResp::player_id
	,"set_player_id",&SessionVerifyResp::set_player_id
	,"clear_username",&SessionVerifyResp::clear_username
	,"username",&SessionVerifyResp::username
	,"set_username",[](SessionVerifyResp& o, const char* str)->void { o.set_username(str); }
	);

scriptPtr->new_usertype<SessionActivateReq>("SessionActivateReq"
	,sol::base_classes
	,sol::bases<google::protobuf::Message>()
	,sol::call_constructor
	,[](google::protobuf::Message* o)->SessionActivateReq*{ return static_cast<SessionActivateReq*>(o); }
	,"clear_token",&SessionActivateReq::clear_token
	,"token",&SessionActivateReq::token
	,"set_token",[](SessionActivateReq& o, const char* str)->void { o.set_token(str); }
	,"clear_player_id",&SessionActivateReq::clear_player_id
	,"player_id",&SessionActivateReq::player_id
	,"set_player_id",&SessionActivateReq::set_player_id
	,"clear_username",&SessionActivateReq::clear_username
	,"username",&SessionActivateReq::username
	,"set_username",[](SessionActivateReq& o, const char* str)->void { o.set_username(str); }
	,"clear_epoch",&SessionActivateReq::clear_epoch
	,"epoch",&SessionActivateReq::epoch
	,"set_epoch",&SessionActivateReq::set_epoch
	,"clear_gate_addr",&SessionActivateReq::clear_gate_addr
	,"gate_addr",&SessionActivateReq::gate_addr
	,"set_gate_addr",[](SessionActivateReq& o, const char* str)->void { o.set_gate_addr(str); }
	);

scriptPtr->new_usertype<SessionActivateResp>("SessionActivateResp"
	,sol::base_classes
	,sol::bases<google::protobuf::Message>()
	,sol::call_constructor
	,[](google::protobuf::Message* o)->SessionActivateResp*{ return static_cast<SessionActivateResp*>(o); }
	,"clear_code",&SessionActivateResp::clear_code
	,"code",&SessionActivateResp::code
	,"set_code",&SessionActivateResp::set_code
	,"clear_message",&SessionActivateResp::clear_message
	,"message",&SessionActivateResp::message
	,"set_message",[](SessionActivateResp& o, const char* str)->void { o.set_message(str); }
	);

scriptPtr->new_usertype<MailSend>("MailSend"
	,sol::base_classes
	,sol::bases<google::protobuf::Message>()
	,sol::call_constructor
	,[](google::protobuf::Message* o)->MailSend*{ return static_cast<MailSend*>(o); }
	,"clear_from",&MailSend::clear_from
	,"from",&MailSend::from
	,"set_from",[](MailSend& o, const char* str)->void { o.set_from(str); }
	,"clear_to",&MailSend::clear_to
	,"to",&MailSend::to
	,"set_to",[](MailSend& o, const char* str)->void { o.set_to(str); }
	,"clear_subject",&MailSend::clear_subject
	,"subject",&MailSend::subject
	,"set_subject",[](MailSend& o, const char* str)->void { o.set_subject(str); }
	,"clear_body",&MailSend::clear_body
	,"body",&MailSend::body
	,"set_body",[](MailSend& o, const char* str)->void { o.set_body(str); }
	);

scriptPtr->new_usertype<MailSendResp>("MailSendResp"
	,sol::base_classes
	,sol::bases<google::protobuf::Message>()
	,sol::call_constructor
	,[](google::protobuf::Message* o)->MailSendResp*{ return static_cast<MailSendResp*>(o); }
	,"clear_code",&MailSendResp::clear_code
	,"code",&MailSendResp::code
	,"set_code",&MailSendResp::set_code
	,"clear_message",&MailSendResp::clear_message
	,"message",&MailSendResp::message
	,"set_message",[](MailSendResp& o, const char* str)->void { o.set_message(str); }
	);

scriptPtr->new_usertype<ChatMessage>("ChatMessage"
	,sol::base_classes
	,sol::bases<google::protobuf::Message>()
	,sol::call_constructor
	,[](google::protobuf::Message* o)->ChatMessage*{ return static_cast<ChatMessage*>(o); }
	,"clear_from",&ChatMessage::clear_from
	,"from",&ChatMessage::from
	,"set_from",[](ChatMessage& o, const char* str)->void { o.set_from(str); }
	,"clear_channel",&ChatMessage::clear_channel
	,"channel",&ChatMessage::channel
	,"set_channel",[](ChatMessage& o, const char* str)->void { o.set_channel(str); }
	,"clear_text",&ChatMessage::clear_text
	,"text",&ChatMessage::text
	,"set_text",[](ChatMessage& o, const char* str)->void { o.set_text(str); }
	);

scriptPtr->new_usertype<ChatMessageResp>("ChatMessageResp"
	,sol::base_classes
	,sol::bases<google::protobuf::Message>()
	,sol::call_constructor
	,[](google::protobuf::Message* o)->ChatMessageResp*{ return static_cast<ChatMessageResp*>(o); }
	,"clear_code",&ChatMessageResp::clear_code
	,"code",&ChatMessageResp::code
	,"set_code",&ChatMessageResp::set_code
	,"clear_message",&ChatMessageResp::clear_message
	,"message",&ChatMessageResp::message
	,"set_message",[](ChatMessageResp& o, const char* str)->void { o.set_message(str); }
	);

}
