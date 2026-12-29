package robot

import (
	"context"
	"errors"
	"io"
	"log/slog"
	"net"
	"testing"
	"time"

	"gbserver/go_services/internal/common/msgids"
	"gbserver/go_services/internal/common/protocol"
	"gbserver/go_services/internal/common/tcpframe"
	msgpb "gbserver/go_services/protobuf"
	"google.golang.org/protobuf/proto"
)

const testSliceID = 4242

func testSession(conn net.Conn) *Session {
	s := &Session{
		VU: 1, RunID: "unit", PlayerID: 42, Timeout: 3 * time.Second,
		Log: slog.New(slog.NewTextHandler(io.Discard, nil)),
		Seq: 100,
	}
	s.Conn = conn
	return s
}

func writeReply(t *testing.T, c net.Conn, metaType uint32, playerID, seq uint64, m proto.Message) {
	t.Helper()
	body, err := proto.Marshal(m)
	if err != nil {
		t.Errorf("marshal: %v", err)
		return
	}
	if err := tcpframe.WriteFrame(c, clientMeta(metaType, playerID, seq), body); err != nil {
		t.Errorf("write frame: %v", err)
	}
}

// readRequest 读一帧并校验 Meta 与消息号，返回 protobuf body。
func readRequest(t *testing.T, c net.Conn, wantType uint32, wantPlayer uint64) (protocol.Meta, []byte) {
	t.Helper()
	meta, body, err := tcpframe.ReadFrame(c)
	if err != nil {
		t.Errorf("read frame: %v", err)
		return protocol.Meta{}, nil
	}
	if meta.Type != wantType || meta.Mode != protocol.ModeMsg || meta.UserUniqueID != wantPlayer {
		t.Errorf("meta = %+v, want type=%d mode=msg uid=%d", meta, wantType, wantPlayer)
	}
	return meta, body
}

func TestEnterSceneRequestAndResponse(t *testing.T) {
	client, server := net.Pipe()
	defer client.Close()
	defer server.Close()
	s := testSession(client)

	go func() {
		meta, body := readRequest(t, server, msgids.TypeGameEnterScene, s.PlayerID)
		var req msgpb.EnterSceneReq
		if err := proto.Unmarshal(body, &req); err != nil {
			t.Errorf("unmarshal req: %v", err)
			return
		}
		if req.GetPlayerId() != s.PlayerID || req.GetSliceId() != testSliceID ||
			req.GetSliceType() != 3 || req.GetSequence() != meta.Sequence {
			t.Errorf("EnterSceneReq = %+v", &req)
		}
		writeReply(t, server, msgids.TypeGameEnterSceneResp, s.PlayerID, meta.Sequence,
			&msgpb.EnterSceneResp{
				Code: 0, Message: "ok", PlayerId: s.PlayerID, SliceId: testSliceID,
				KcpAddr: "127.0.0.1:12300", Conv: 7, Token: "42:9", Epoch: 9,
				Sequence: meta.Sequence, SceneInstance: 2,
			})
	}()

	if err := s.EnterScene(context.Background(), testSliceID, 3); err != nil {
		t.Fatalf("EnterScene: %v", err)
	}
	if s.SliceID != testSliceID || s.SliceType != 3 || s.SceneAddr != "127.0.0.1:12300" ||
		s.SceneConv != 7 || s.SceneEpoch != 9 || s.SceneInstance != 2 || s.SceneToken != "42:9" {
		t.Errorf("场景状态 = %+v", s)
	}
}

func TestEnterSceneRejectsBadResponse(t *testing.T) {
	tests := []struct {
		name     string
		metaType uint32
		resp     *msgpb.EnterSceneResp
		kind     string
	}{
		{"server 拒绝", msgids.TypeGameEnterSceneResp,
			&msgpb.EnterSceneResp{Code: 6, Message: "no_scene_available"}, ErrKindServer},
		{"消息号不符", msgids.TypeGameClientEcho,
			&msgpb.EnterSceneResp{Code: 0}, ErrKindAssert},
		{"片 ID 不符", msgids.TypeGameEnterSceneResp,
			&msgpb.EnterSceneResp{Code: 0, PlayerId: 42, SliceId: 1,
				KcpAddr: "127.0.0.1:12300", SceneInstance: 1}, ErrKindAssert},
		{"缺 KCP 地址", msgids.TypeGameEnterSceneResp,
			&msgpb.EnterSceneResp{Code: 0, PlayerId: 42, SliceId: testSliceID,
				SceneInstance: 1}, ErrKindAssert},
		{"缺 scene 实例", msgids.TypeGameEnterSceneResp,
			&msgpb.EnterSceneResp{Code: 0, PlayerId: 42, SliceId: testSliceID,
				KcpAddr: "127.0.0.1:12300"}, ErrKindAssert},
	}
	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			client, server := net.Pipe()
			defer client.Close()
			defer server.Close()
			s := testSession(client)
			go func() {
				meta, _ := readRequest(t, server, msgids.TypeGameEnterScene, s.PlayerID)
				if tc.resp.Sequence == 0 {
					tc.resp.Sequence = meta.Sequence
				}
				writeReply(t, server, tc.metaType, s.PlayerID, meta.Sequence, tc.resp)
			}()
			err := s.EnterScene(context.Background(), testSliceID, 1)
			var se *StepError
			if !errors.As(err, &se) || se.Kind != tc.kind {
				t.Errorf("错误 = %v, want kind=%s", err, tc.kind)
			}
		})
	}
}

func TestEnterSceneValidatesPreconditions(t *testing.T) {
	s := &Session{PlayerID: 42, Timeout: time.Second}
	if err := s.EnterScene(context.Background(), 0, 1); err == nil {
		t.Error("slice_id=0 应被拒绝")
	}
	client, server := net.Pipe()
	defer client.Close()
	defer server.Close()
	s2 := testSession(client)
	s2.PlayerID = 0
	if err := s2.EnterScene(context.Background(), testSliceID, 1); err == nil {
		t.Error("未登录应被拒绝")
	}
}

func TestConnectSceneUsesInjectedDial(t *testing.T) {
	s := &Session{Timeout: time.Second, SceneAddr: "127.0.0.1:12300"}
	called := ""
	dials := 0
	s.DialKCP = func(addr string, timeout time.Duration) (net.Conn, error) {
		called, dials = addr, dials+1
		c, _ := net.Pipe()
		return c, nil
	}
	if err := s.ConnectScene(context.Background()); err != nil {
		t.Fatalf("ConnectScene: %v", err)
	}
	first := s.SceneConn
	if called != s.SceneAddr || first == nil {
		t.Errorf("dial addr=%q conn=%v", called, first)
	}
	// 幂等：再次直连会先关旧连接，换一条新连接，不会泄漏
	if err := s.ConnectScene(context.Background()); err != nil {
		t.Fatalf("二次 ConnectScene: %v", err)
	}
	if dials != 2 || s.SceneConn == first {
		t.Errorf("dials=%d 复用旧连接=%v", dials, s.SceneConn == first)
	}
	_ = first.Close()
	s.CloseScene()
	s.CloseScene()
	if s.SceneConn != nil {
		t.Error("CloseScene 后 SceneConn 应为空")
	}

	empty := &Session{Timeout: time.Second}
	if err := empty.ConnectScene(context.Background()); err == nil {
		t.Error("没有 kcp_addr 时应被拒绝")
	}
}

func TestSceneEnterActionLeaveRoundTrip(t *testing.T) {
	client, server := net.Pipe()
	defer client.Close()
	defer server.Close()
	s := testSession(client)
	s.SliceID = testSliceID
	s.SceneAddr = "127.0.0.1:12300"
	s.SceneConn = client

	go func() {
		// 首包 enter：必须携带片 ID
		meta, body := readRequest(t, server, msgids.TypeSceneClientMsg, s.PlayerID)
		var req msgpb.SceneClientMessage
		if err := proto.Unmarshal(body, &req); err != nil {
			t.Errorf("unmarshal: %v", err)
			return
		}
		if req.GetSceneId() != testSliceID || req.GetOp() != SceneOpEnter ||
			req.GetPlayerId() != s.PlayerID || req.GetSequence() != meta.Sequence {
			t.Errorf("首包 = %+v", &req)
		}
		writeReply(t, server, msgids.TypeSceneReply, s.PlayerID, meta.Sequence,
			&msgpb.SceneReply{Code: 0, Message: "entered", PlayerId: s.PlayerID,
				SceneId: testSliceID, Op: SceneOpEnter, Sequence: meta.Sequence})

		// 动作广播：payload 原样返回
		meta2, body2 := readRequest(t, server, msgids.TypeSceneClientMsg, s.PlayerID)
		var act msgpb.SceneClientMessage
		if err := proto.Unmarshal(body2, &act); err != nil {
			t.Errorf("unmarshal action: %v", err)
			return
		}
		if act.GetOp() != SceneOpAction || act.GetSceneId() != testSliceID {
			t.Errorf("动作包 = %+v", &act)
		}
		writeReply(t, server, msgids.TypeSceneReply, s.PlayerID, meta2.Sequence,
			&msgpb.SceneReply{Code: 0, Message: "action", PlayerId: s.PlayerID,
				SceneId: testSliceID, Op: SceneOpAction, Payload: act.GetPayload(),
				Sequence: meta2.Sequence})

		// 离开：scene 删实体路由表项
		meta3, body3 := readRequest(t, server, msgids.TypeSceneClientMsg, s.PlayerID)
		var leave msgpb.SceneClientMessage
		if err := proto.Unmarshal(body3, &leave); err != nil {
			t.Errorf("unmarshal leave: %v", err)
			return
		}
		if leave.GetOp() != SceneOpLeave {
			t.Errorf("离开包 = %+v", &leave)
		}
		writeReply(t, server, msgids.TypeSceneReply, s.PlayerID, meta3.Sequence,
			&msgpb.SceneReply{Code: 0, Message: "left", PlayerId: s.PlayerID,
				SceneId: testSliceID, Op: SceneOpLeave, Sequence: meta3.Sequence})
	}()

	if err := s.SceneEnter(context.Background()); err != nil {
		t.Fatalf("SceneEnter: %v", err)
	}
	if !s.SceneEntered {
		t.Error("SceneEntered 应为 true")
	}
	const payload = "hello slice 4242"
	if err := s.SceneAction(context.Background(), payload); err != nil {
		t.Fatalf("SceneAction: %v", err)
	}
	if len(s.SceneActions) != 1 || s.SceneActions[0] != payload {
		t.Errorf("SceneActions = %v", s.SceneActions)
	}
	if err := s.SceneLeave(context.Background()); err != nil {
		t.Fatalf("SceneLeave: %v", err)
	}
	if s.SceneConn != nil || s.SceneEntered {
		t.Error("离开后应关闭 KCP 连接并清除进入标记")
	}
}

func TestSceneReplyMismatch(t *testing.T) {
	tests := []struct {
		name     string
		metaType uint32
		reply    *msgpb.SceneReply
		kind     string
	}{
		{"scene 拒绝", msgids.TypeSceneReply,
			&msgpb.SceneReply{Code: 2, Message: "not_in_scene"}, ErrKindServer},
		{"消息号不符", msgids.TypeSceneClientMsg, &msgpb.SceneReply{Code: 0}, ErrKindAssert},
		{"op 不符", msgids.TypeSceneReply,
			&msgpb.SceneReply{Code: 0, Message: "entered", PlayerId: 42,
				SceneId: testSliceID, Op: SceneOpAction}, ErrKindAssert},
		{"片 ID 不符", msgids.TypeSceneReply,
			&msgpb.SceneReply{Code: 0, Message: "entered", PlayerId: 42,
				SceneId: 1, Op: SceneOpEnter}, ErrKindAssert},
	}
	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			client, server := net.Pipe()
			defer client.Close()
			defer server.Close()
			s := testSession(client)
			s.SliceID = testSliceID
			s.SceneConn = client
			go func() {
				meta, _ := readRequest(t, server, msgids.TypeSceneClientMsg, s.PlayerID)
				if tc.reply.Sequence == 0 {
					tc.reply.Sequence = meta.Sequence
				}
				writeReply(t, server, tc.metaType, s.PlayerID, meta.Sequence, tc.reply)
			}()
			err := s.SceneEnter(context.Background())
			var se *StepError
			if !errors.As(err, &se) || se.Kind != tc.kind {
				t.Errorf("错误 = %v, want kind=%s", err, tc.kind)
			}
		})
	}
}

func TestSceneRoundTripRequiresSliceAndConn(t *testing.T) {
	s := &Session{PlayerID: 42, Timeout: time.Second}
	if _, err := s.sceneRoundTrip(context.Background(), SceneOpEnter, ""); err == nil {
		t.Error("未直连应被拒绝")
	}
	client, server := net.Pipe()
	defer client.Close()
	defer server.Close()
	s.SceneConn = client
	if _, err := s.sceneRoundTrip(context.Background(), SceneOpEnter, ""); err == nil {
		t.Error("缺少片 ID 应被拒绝")
	}
}

func TestScenePingPong(t *testing.T) {
	if err := (&Session{PlayerID: 42, Timeout: time.Second}).ScenePingPong(context.Background()); err == nil {
		t.Error("未直连 scene 时 ScenePingPong 应被拒绝")
	}

	client, server := net.Pipe()
	defer client.Close()
	defer server.Close()
	s := testSession(client)
	s.SceneConn = client
	s.SceneEntered = true

	go func() {
		meta, body := readRequest(t, server, msgids.TypeHeartbeatPing, s.PlayerID)
		var ping msgpb.Ping
		if err := proto.Unmarshal(body, &ping); err != nil {
			t.Errorf("unmarshal ping: %v", err)
			return
		}
		if ping.GetTimestampMs() == 0 {
			t.Error("场景 ping 时间戳不应为 0")
		}
		writeReply(t, server, msgids.TypeHeartbeatPong, s.PlayerID, meta.Sequence, &msgpb.Pong{
			TimestampMs: ping.GetTimestampMs(),
		})
	}()

	if err := s.ScenePingPong(context.Background()); err != nil {
		t.Fatalf("ScenePingPong: %v", err)
	}
	// 连接保持可用（心跳不应关闭 scene 直连）
	if s.SceneConn == nil || !s.SceneEntered {
		t.Error("ScenePingPong 不应清理场景直连状态")
	}
}
