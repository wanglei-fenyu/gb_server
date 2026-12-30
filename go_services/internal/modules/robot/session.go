package robot

import (
	"context"
	"errors"
	"fmt"
	"log/slog"
	"net"
	"net/http"
	"strings"
	"time"

	"gbserver/go_services/internal/common/msgids"
	"gbserver/go_services/internal/common/protocol"
	"gbserver/go_services/internal/common/tcpframe"
	msgpb "gbserver/go_services/protobuf"
	"google.golang.org/protobuf/proto"
)

// Account 是一个虚拟用户绑定的测试账号。
type Account struct {
	Username string `yaml:"username"`
	Password string `yaml:"password"`
}

// Session 是一个虚拟用户在一轮执行中的共享上下文：
// 前置用例写入 player_id / token / gateway / conn，后续用例直接复用。
type Session struct {
	VU           int
	RunID        string
	Account      Account
	LoginBaseURL string
	Timeout      time.Duration
	HTTPDo       func(*http.Request) (*http.Response, error)
	Dial         func(network, address string, timeout time.Duration) (net.Conn, error)
	// DialKCP 可注入以脱离真实 UDP 做单测；nil 时使用默认 DialKCP。
	DialKCP func(addr string, timeout time.Duration) (net.Conn, error)
	Log     *slog.Logger

	// 由用例填充的会话状态
	Seq          uint64
	PlayerID     uint64
	Token        string
	Gateway      string
	Group        int32
	GameInstance int32
	Epoch        uint64
	Conn         net.Conn
	PongReceived bool
	Echoes       []string

	// 场景片直连状态：game 下发地址 → KCP 直连 scene → 首包携带片 ID 进入。
	SliceID       uint64
	SliceType     uint32
	SceneAddr     string
	SceneToken    string
	SceneConv     uint32
	SceneEpoch    uint64
	SceneInstance int32
	SceneConn     net.Conn
	SceneEntered  bool
	SceneActions  []string

	// 玩家业务数据（MongoDB）：set 用例成功后记下期望值，后续 get 校验持久化。
	PlayerDataKnown   bool
	PlayerDataExists  bool
	PlayerDataLevel   int32
	PlayerDataExp     int64
	PlayerDataCreated bool
}

// NextSeq 返回本会话内递增的业务序号（从 1 开始）。
func (s *Session) NextSeq() uint64 {
	s.Seq++
	return s.Seq
}

func (s *Session) base() string {
	return strings.TrimRight(s.LoginBaseURL, "/")
}

func (s *Session) options() Options {
	return Options{
		LoginBaseURL: s.LoginBaseURL,
		Username:     s.Account.Username,
		Password:     s.Account.Password,
		Timeout:      s.Timeout,
		Log:          s.Log,
		HTTPDo:       s.HTTPDo,
		Dial:         s.Dial,
		DialKCP:      s.DialKCP,
	}
}

// Close 释放 gate TCP 与 scene KCP 连接（幂等）。
func (s *Session) Close() {
	s.CloseScene()
	if s.Conn != nil {
		_ = s.Conn.Close()
		s.Conn = nil
	}
}

// CloseScene 只释放 scene KCP 直连（幂等），gate 连接保持在线。
func (s *Session) CloseScene() {
	if s.SceneConn != nil {
		_ = s.SceneConn.Close()
		s.SceneConn = nil
	}
	s.SceneEntered = false
}

// applyDeadline 按当前 step 的 ctx 与会话超时收紧 conn deadline，
// 保证后续步骤不会因为 ctx 无 deadline 而永久阻塞。
func (s *Session) applyDeadline(ctx context.Context) error {
	if s.Conn == nil {
		return errors.New("robot: 尚未连接 gate")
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
	return s.Conn.SetDeadline(time.Now().Add(d))
}

// Register 执行注册；strict=false 时 409（账号已存在）视为幂等成功。
func (s *Session) Register(ctx context.Context, strict bool) error {
	o := s.options()
	body, status, err := o.post(ctx, s.base()+"/api/register",
		map[string]string{"username": s.Account.Username, "password": s.Account.Password})
	if err != nil {
		return NewStepError(ErrKindNetwork, fmt.Errorf("注册请求失败: %w", err))
	}
	if status == http.StatusConflict {
		if strict {
			return NewStepError(ErrKindServer, fmt.Errorf("注册失败 status=409 body=%s", body))
		}
		s.Log.Info("账号已存在，继续后续用例", "username", s.Account.Username)
		return nil
	}
	if status != http.StatusOK {
		return NewStepError(ErrKindServer, fmt.Errorf("注册失败 status=%d body=%s", status, body))
	}
	return nil
}

// Login 解析登录响应并填充会话状态。
func (s *Session) Login(ctx context.Context) error {
	o := s.options()
	body, status, err := o.post(ctx, s.base()+"/api/login",
		map[string]string{"username": s.Account.Username, "password": s.Account.Password})
	if err != nil {
		return NewStepError(ErrKindNetwork, fmt.Errorf("登录请求失败: %w", err))
	}
	if status != http.StatusOK {
		return NewStepError(ErrKindServer, fmt.Errorf("登录 HTTP 状态 %d: %s", status, body))
	}
	d, err := ParseLoginResponse(body)
	if err != nil {
		return NewStepError(ErrKindAssert, err)
	}
	s.PlayerID = d.PlayerID
	s.Token = d.Token
	s.Gateway = d.Gateway
	s.Group = d.Group
	s.GameInstance = d.GameInstance
	s.Epoch = d.Epoch
	return nil
}

// ConnectGate 按登录返回的 gate 地址建立 TCP 连接。
func (s *Session) ConnectGate(ctx context.Context) error {
	if s.Gateway == "" {
		return NewStepError(ErrKindAssert, errors.New("登录响应缺少 gateway"))
	}
	o := s.options()
	conn, err := o.Dial("tcp", s.Gateway, o.Timeout)
	if err != nil {
		return NewStepError(ErrKindNetwork, fmt.Errorf("连接 gate %s 失败: %w", s.Gateway, err))
	}
	s.Close()
	s.Conn = conn
	if err := s.applyDeadline(ctx); err != nil {
		s.Close()
		return err
	}
	return nil
}

// frameErrKind 区分「读/写超时」与「连接已断」，避免把偶发超时误判为断线。
func frameErrKind(err error) string {
	if errors.Is(err, context.DeadlineExceeded) {
		return ErrKindTimeout
	}
	msg := strings.ToLower(err.Error())
	if strings.Contains(msg, "timeout") {
		return ErrKindTimeout
	}
	return ErrKindNetwork
}

// PingPong 发送心跳并校验 pong 时间戳。
func (s *Session) PingPong(ctx context.Context) error {
	if err := s.applyDeadline(ctx); err != nil {
		return NewStepError(frameErrKind(err), err)
	}
	ping := &msgpb.Ping{TimestampMs: uint64(time.Now().UnixMilli())}
	body, err := proto.Marshal(ping)
	if err != nil {
		return NewStepError(ErrKindInternal, err)
	}
	if err := tcpframe.WriteFrame(s.Conn,
		clientMeta(msgids.TypeHeartbeatPing, s.PlayerID, 0), body); err != nil {
		return NewStepError(frameErrKind(err), fmt.Errorf("发送 ping 失败: %w", err))
	}
	meta, resp, err := tcpframe.ReadFrame(s.Conn)
	if err != nil {
		return NewStepError(frameErrKind(err), fmt.Errorf("读取 pong 失败: %w", err))
	}
	if meta.Type != msgids.TypeHeartbeatPong {
		return NewStepError(ErrKindAssert,
			fmt.Errorf("期望 pong type=%d，实际 %d", msgids.TypeHeartbeatPong, meta.Type))
	}
	var pong msgpb.Pong
	if err := proto.Unmarshal(resp, &pong); err != nil {
		return NewStepError(ErrKindAssert, fmt.Errorf("解析 pong 失败: %w", err))
	}
	if pong.GetTimestampMs() != ping.GetTimestampMs() {
		return NewStepError(ErrKindAssert,
			fmt.Errorf("pong 时间戳不匹配: got %d want %d", pong.GetTimestampMs(), ping.GetTimestampMs()))
	}
	s.PongReceived = true
	return nil
}

// SendEcho 发一条 ClientMessage 并校验 EchoMessage 回包。
func (s *Session) SendEcho(ctx context.Context, sequence uint64, payload string) error {
	if err := s.applyDeadline(ctx); err != nil {
		return NewStepError(frameErrKind(err), err)
	}
	msg := &msgpb.ClientMessage{PlayerId: s.PlayerID, Payload: payload, Sequence: sequence, Token: s.Token}
	body, err := proto.Marshal(msg)
	if err != nil {
		return NewStepError(ErrKindInternal, err)
	}
	if err := tcpframe.WriteFrame(s.Conn,
		clientMeta(msgids.TypeGameClientMsg, s.PlayerID, sequence), body); err != nil {
		return NewStepError(frameErrKind(err), fmt.Errorf("发送 ClientMessage 失败: %w", err))
	}
	meta, resp, err := tcpframe.ReadFrame(s.Conn)
	if err != nil {
		return NewStepError(frameErrKind(err), fmt.Errorf("读取 echo 失败: %w", err))
	}
	if err := VerifyEcho(meta, resp, s.PlayerID, sequence, payload); err != nil {
		return NewStepError(ErrKindAssert, err)
	}
	s.Echoes = append(s.Echoes, payload)
	return nil
}

// Assert 是用例内通用的断言辅助：失败统一记为 assert 类错误。
func Assert(ok bool, format string, args ...any) error {
	if ok {
		return nil
	}
	return NewStepError(ErrKindAssert, fmt.Errorf(format, args...))
}

// EnsureProtocolMeta 校验回包 Meta 的 user_unique_id 与请求一致。
func EnsureProtocolMeta(meta protocol.Meta, playerID uint64) error {
	return Assert(meta.UserUniqueID == playerID,
		"回包 user_unique_id=%d，期望 %d", meta.UserUniqueID, playerID)
}
