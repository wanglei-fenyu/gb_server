package robot

import (
	"context"
	"errors"
	"fmt"
	"time"

	"gbserver/go_services/internal/common/msgids"
	"gbserver/go_services/internal/common/tcpframe"
	msgpb "gbserver/go_services/protobuf"
	"google.golang.org/protobuf/proto"
)

// 场景操作码，与 resource/proto/msg.proto 的 SceneClientMessage.op 一致。
const (
	SceneOpEnter  uint32 = 0 // 进入/切换场景片，scene_id 即 slice_id
	SceneOpLeave  uint32 = 1 // 离开当前片，解绑玩家实体路由
	SceneOpAction uint32 = 2 // 场景内动作，广播给同片所有玩家
)

// sceneDeadline 按当前 step 的 ctx 与会话超时收紧 KCP 连接 deadline。
// UDP/KCP 没有 TCP 那样的断链通知，靠 deadline 把「对端不可达」变成可判定的超时。
func (s *Session) sceneDeadline(ctx context.Context) error {
	if s.SceneConn == nil {
		return errors.New("robot: 尚未连接 scene")
	}
	d := s.Timeout
	if d <= 0 {
		d = 5 * time.Second
	}
	if dl, ok := ctx.Deadline(); ok {
		if left := time.Until(dl); left < d {
			d = left
		}
	}
	if d <= 0 {
		return context.DeadlineExceeded
	}
	return s.SceneConn.SetDeadline(time.Now().Add(d))
}

// EnterScene 经 gate 向 game 请求进入场景片，校验回包里的 scene KCP 直连地址。
// 链路：client --TCP--> gate --TCP--> game --TCP--> gate --TCP--> client
// （gate 与 scene 之间没有 TCP，scene 的地址由 game 查片归属目录后下发）。
func (s *Session) EnterScene(ctx context.Context, sliceID uint64, sliceType uint32) error {
	if err := s.applyDeadline(ctx); err != nil {
		return NewStepError(frameErrKind(err), err)
	}
	if s.PlayerID == 0 {
		return NewStepError(ErrKindAssert, errors.New("enter_scene 前必须完成登录"))
	}
	if sliceID == 0 {
		return NewStepError(ErrKindAssert, errors.New("enter_scene 需要非零 slice_id"))
	}
	seq := s.NextSeq()
	req := &msgpb.EnterSceneReq{
		PlayerId: s.PlayerID, SliceId: sliceID, SliceType: sliceType, Sequence: seq, Token: s.Token,
	}
	body, err := proto.Marshal(req)
	if err != nil {
		return NewStepError(ErrKindInternal, err)
	}
	if err := tcpframe.WriteFrame(s.Conn,
		clientMeta(msgids.TypeGameEnterScene, s.PlayerID, seq), body); err != nil {
		return NewStepError(frameErrKind(err), fmt.Errorf("发送 EnterSceneReq 失败: %w", err))
	}
	meta, resp, err := tcpframe.ReadFrame(s.Conn)
	if err != nil {
		return NewStepError(frameErrKind(err), fmt.Errorf("读取 EnterSceneResp 失败: %w", err))
	}
	if meta.Type != msgids.TypeGameEnterSceneResp {
		return NewStepError(ErrKindAssert,
			fmt.Errorf("期望 EnterSceneResp type=%d，实际 %d", msgids.TypeGameEnterSceneResp, meta.Type))
	}
	if err := EnsureProtocolMeta(meta, s.PlayerID); err != nil {
		return err
	}
	var reply msgpb.EnterSceneResp
	if err := proto.Unmarshal(resp, &reply); err != nil {
		return NewStepError(ErrKindAssert, fmt.Errorf("解析 EnterSceneResp 失败: %w", err))
	}
	if reply.GetCode() != 0 {
		return NewStepError(ErrKindServer,
			fmt.Errorf("game 拒绝进入场景 code=%d msg=%s", reply.GetCode(), reply.GetMessage()))
	}
	if err := Assert(reply.GetPlayerId() == s.PlayerID,
		"EnterSceneResp player_id=%d，期望 %d", reply.GetPlayerId(), s.PlayerID); err != nil {
		return err
	}
	if err := Assert(reply.GetSliceId() == sliceID,
		"EnterSceneResp slice_id=%d，期望 %d", reply.GetSliceId(), sliceID); err != nil {
		return err
	}
	if err := Assert(reply.GetSequence() == seq,
		"EnterSceneResp sequence=%d，期望 %d", reply.GetSequence(), seq); err != nil {
		return err
	}
	if reply.GetKcpAddr() == "" {
		return NewStepError(ErrKindAssert, errors.New("EnterSceneResp 缺少 kcp_addr"))
	}
	if reply.GetSceneInstance() <= 0 {
		return NewStepError(ErrKindAssert, errors.New("EnterSceneResp 缺少 scene_instance"))
	}
	s.SliceID = sliceID
	s.SliceType = sliceType
	s.SceneAddr = reply.GetKcpAddr()
	s.SceneToken = reply.GetToken()
	s.SceneConv = reply.GetConv()
	s.SceneEpoch = reply.GetEpoch()
	s.SceneInstance = reply.GetSceneInstance()
	return nil
}

// ConnectScene 用 game 下发的 kcp_addr 直连 scene（不经 gate）。
func (s *Session) ConnectScene(ctx context.Context) error {
	if s.SceneAddr == "" {
		return NewStepError(ErrKindAssert, errors.New("直连 scene 前必须先请求进入场景"))
	}
	dial := s.DialKCP
	if dial == nil {
		dial = DialKCP
	}
	timeout := s.Timeout
	if timeout <= 0 {
		timeout = 5 * time.Second
	}
	conn, err := dial(s.SceneAddr, timeout)
	if err != nil {
		return NewStepError(ErrKindNetwork,
			fmt.Errorf("KCP 直连 scene %s 失败: %w", s.SceneAddr, err))
	}
	s.CloseScene()
	s.SceneConn = conn
	if err := s.sceneDeadline(ctx); err != nil {
		s.CloseScene()
		return NewStepError(frameErrKind(err), err)
	}
	return nil
}

// sceneRoundTrip 发一条 SceneClientMessage 并读回 SceneReply，校验帧头与业务字段。
// KCP 连接上跑的帧与 TCP 完全相同，复用 tcpframe。
func (s *Session) sceneRoundTrip(ctx context.Context, op uint32, payload string) (*msgpb.SceneReply, error) {
	if err := s.sceneDeadline(ctx); err != nil {
		// 未直连 / 没有片 ID 属于用例前置条件缺失，不是网络故障。
		return nil, NewStepError(ErrKindAssert, err)
	}
	if s.SliceID == 0 {
		return nil, NewStepError(ErrKindAssert, errors.New("首包必须携带场景片 ID"))
	}
	seq := s.NextSeq()
	req := &msgpb.SceneClientMessage{
		PlayerId: s.PlayerID,
		SceneId:  s.SliceID, // 片 ID：scene 侧据此查「片 ID → Worker」全局映射表
		Op:       op,
		Payload:  payload,
		Sequence: seq,
		Token:    s.SceneToken,
	}
	body, err := proto.Marshal(req)
	if err != nil {
		return nil, NewStepError(ErrKindInternal, err)
	}
	if err := tcpframe.WriteFrame(s.SceneConn,
		clientMeta(msgids.TypeSceneClientMsg, s.PlayerID, seq), body); err != nil {
		return nil, NewStepError(frameErrKind(err), fmt.Errorf("发送 SceneClientMessage 失败: %w", err))
	}
	meta, resp, err := tcpframe.ReadFrame(s.SceneConn)
	if err != nil {
		return nil, NewStepError(frameErrKind(err), fmt.Errorf("读取 SceneReply 失败: %w", err))
	}
	if meta.Type != msgids.TypeSceneReply {
		return nil, NewStepError(ErrKindAssert,
			fmt.Errorf("期望 SceneReply type=%d，实际 %d", msgids.TypeSceneReply, meta.Type))
	}
	if err := EnsureProtocolMeta(meta, s.PlayerID); err != nil {
		return nil, err
	}
	var reply msgpb.SceneReply
	if err := proto.Unmarshal(resp, &reply); err != nil {
		return nil, NewStepError(ErrKindAssert, fmt.Errorf("解析 SceneReply 失败: %w", err))
	}
	if reply.GetCode() != 0 {
		return nil, NewStepError(ErrKindServer,
			fmt.Errorf("scene 返回错误 code=%d msg=%s", reply.GetCode(), reply.GetMessage()))
	}
	if err := Assert(reply.GetPlayerId() == s.PlayerID,
		"SceneReply player_id=%d，期望 %d", reply.GetPlayerId(), s.PlayerID); err != nil {
		return nil, err
	}
	if err := Assert(reply.GetSceneId() == s.SliceID,
		"SceneReply scene_id=%d，期望片 ID %d", reply.GetSceneId(), s.SliceID); err != nil {
		return nil, err
	}
	if err := Assert(reply.GetOp() == op,
		"SceneReply op=%d，期望 %d", reply.GetOp(), op); err != nil {
		return nil, err
	}
	if err := Assert(reply.GetSequence() == seq,
		"SceneReply sequence=%d，期望 %d", reply.GetSequence(), seq); err != nil {
		return nil, err
	}
	return &reply, nil
}

// ScenePingPong 在已建立的 scene KCP 直连上发协议层心跳并校验 pong 时间戳。
// UDP/KCP 无连接关闭语义，scene 侧按 heartbeat.client 判定半开连接；
// 客户端须在场景连接上定期发 ping 才能保持场景内玩家不被超时移出。
func (s *Session) ScenePingPong(ctx context.Context) error {
	if err := s.sceneDeadline(ctx); err != nil {
		return NewStepError(ErrKindAssert, err)
	}
	ping := &msgpb.Ping{TimestampMs: uint64(time.Now().UnixMilli())}
	body, err := proto.Marshal(ping)
	if err != nil {
		return NewStepError(ErrKindInternal, err)
	}
	if err := tcpframe.WriteFrame(s.SceneConn,
		clientMeta(msgids.TypeHeartbeatPing, s.PlayerID, 0), body); err != nil {
		return NewStepError(frameErrKind(err), fmt.Errorf("发送场景 ping 失败: %w", err))
	}
	meta, resp, err := tcpframe.ReadFrame(s.SceneConn)
	if err != nil {
		return NewStepError(frameErrKind(err), fmt.Errorf("读取场景 pong 失败: %w", err))
	}
	if meta.Type != msgids.TypeHeartbeatPong {
		return NewStepError(ErrKindAssert,
			fmt.Errorf("期望场景 pong type=%d，实际 %d", msgids.TypeHeartbeatPong, meta.Type))
	}
	if err := EnsureProtocolMeta(meta, s.PlayerID); err != nil {
		return err
	}
	var pong msgpb.Pong
	if err := proto.Unmarshal(resp, &pong); err != nil {
		return NewStepError(ErrKindAssert, fmt.Errorf("解析场景 pong 失败: %w", err))
	}
	if pong.GetTimestampMs() != ping.GetTimestampMs() {
		return NewStepError(ErrKindAssert,
			fmt.Errorf("场景 pong 时间戳不匹配: got %d want %d", pong.GetTimestampMs(), ping.GetTimestampMs()))
	}
	return nil
}

// SceneEnter 直连后的首包：携带片 ID 进入场景片，scene 完成搬家 + 实体路由绑定后回 ack。
func (s *Session) SceneEnter(ctx context.Context) error {
	reply, err := s.sceneRoundTrip(ctx, SceneOpEnter, "")
	if err != nil {
		return err
	}
	if err := Assert(reply.GetMessage() == "entered",
		"进入场景片回包 message=%q，期望 entered", reply.GetMessage()); err != nil {
		return err
	}
	s.SceneEntered = true
	return nil
}

// SceneAction 在片内发一条动作，校验广播回包把 payload 原样送回。
func (s *Session) SceneAction(ctx context.Context, payload string) error {
	reply, err := s.sceneRoundTrip(ctx, SceneOpAction, payload)
	if err != nil {
		return err
	}
	if err := Assert(reply.GetMessage() == "action",
		"场景动作回包 message=%q，期望 action", reply.GetMessage()); err != nil {
		return err
	}
	if err := Assert(reply.GetPayload() == payload,
		"场景动作回包 payload=%q，期望 %q", reply.GetPayload(), payload); err != nil {
		return err
	}
	s.SceneActions = append(s.SceneActions, payload)
	return nil
}

// SceneLeave 离开片并关闭 KCP 直连（scene 会删除玩家实体路由表项）。
func (s *Session) SceneLeave(ctx context.Context) error {
	reply, err := s.sceneRoundTrip(ctx, SceneOpLeave, "")
	if err != nil {
		return err
	}
	if err := Assert(reply.GetMessage() == "left",
		"离开场景片回包 message=%q，期望 left", reply.GetMessage()); err != nil {
		return err
	}
	s.CloseScene()
	return nil
}
