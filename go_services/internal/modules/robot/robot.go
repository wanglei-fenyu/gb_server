// Package robot 是全链路自测机器人：形式与其他 Go 服务一致（cmd/robot +
// internal/modules/robot，复用 common 的 msgids / protocol / tcpframe / logging），
// 区别只在它是主动发起请求的客户端，不监听 HTTP、不注册 etcd。
//
// 自测链路：
//
//	POST /api/register → login → db(auth.register)
//	POST /api/login    → login → db(auth.login) → db(route.pick)
//	                  → game(game.<g>.<i>.player.login) → 返回同组 gate 地址
//	TCP 连 gate → 协议层 ping/pong → ClientMessage → gate 转发同组 game → EchoMessage 回包
//
// 场景片直连链路（用例 7..11）：
//
//	client --TCP--> gate --TCP--> game：EnterSceneReq(slice_id) → EnterSceneResp(kcp_addr)
//	client --KCP--> scene：首包 SceneClientMessage(op=enter, scene_id=slice_id)
//	                     → SceneReply(entered)，之后可 action / leave
//
// gate 与 scene 之间只有 NATS；KCP 帧与 TCP 帧同构（24B 头 + 30B Meta + protobuf）。
package robot

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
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

// Options 是一次自测的运行参数。
type Options struct {
	LoginBaseURL string // 例如 http://127.0.0.1:18500
	Username     string
	Password     string
	Messages     []string // 逐条发送并校验 echo
	Timeout      time.Duration
	Log          *slog.Logger
	// HTTPDo 可注入以脱离真实 HTTP 服务做单测；nil 时使用默认 http.Client。
	HTTPDo func(*http.Request) (*http.Response, error)
	// Dial 可注入以脱离真实 TCP 做单测；nil 时使用 net.DialTimeout。
	Dial func(network, address string, timeout time.Duration) (net.Conn, error)
	// DialKCP 可注入以脱离真实 UDP 做单测；nil 时使用默认 DialKCP。
	DialKCP func(addr string, timeout time.Duration) (net.Conn, error)
}

// LoginData 是 login 服务 /api/login 返回的 data 段。
type LoginData struct {
	PlayerID     uint64 `json:"player_id"`
	Token        string `json:"token"`
	Gateway      string `json:"gateway"`
	Group        int32  `json:"group"`
	GameInstance int32  `json:"game_instance"`
	Epoch        uint64 `json:"epoch"`
	ExpiresIn    int64  `json:"expires_in"`
}

// Result 汇总一次自测的结果，便于 CI 断言。
type Result struct {
	PlayerID     uint64
	Token        string
	Gateway      string
	Group        int32
	GameInstance int32
	Epoch        uint64
	Echoes       []string
	PongReceived bool
}

type envelope struct {
	Code int             `json:"code"`
	Msg  string          `json:"msg"`
	Data json.RawMessage `json:"data"`
}

// ParseLoginResponse 解析 /api/login 响应（纯函数，供单测）。
func ParseLoginResponse(body []byte) (*LoginData, error) {
	var env envelope
	if err := json.Unmarshal(body, &env); err != nil {
		return nil, fmt.Errorf("解析登录响应失败: %w", err)
	}
	if env.Code != 0 {
		return nil, fmt.Errorf("登录失败 code=%d msg=%s", env.Code, env.Msg)
	}
	var d LoginData
	if err := json.Unmarshal(env.Data, &d); err != nil {
		return nil, fmt.Errorf("解析登录 data 失败: %w", err)
	}
	if d.PlayerID == 0 || d.Gateway == "" {
		return nil, errors.New("登录响应缺少 player_id 或 gateway")
	}
	return &d, nil
}

// clientMeta 构造客户端 → gate 的业务消息 Meta。
func clientMeta(msgType uint32, playerID, sequence uint64) protocol.Meta {
	return protocol.Meta{
		Mode:         protocol.ModeMsg,
		UserUniqueID: playerID,
		Type:         msgType,
		Sequence:     sequence,
	}
}

// Run 执行一次完整自测；io 能力（HTTP / Dial）可通过 Options 注入。
func Run(ctx context.Context, opts Options) (*Result, error) {
	if opts.LoginBaseURL == "" || opts.Username == "" || opts.Password == "" {
		return nil, errors.New("robot: 缺少 login 地址或账号密码")
	}
	if opts.Timeout <= 0 {
		opts.Timeout = 5 * time.Second
	}
	if opts.Log == nil {
		opts.Log = slog.Default()
	}
	if opts.HTTPDo == nil {
		c := &http.Client{Timeout: opts.Timeout}
		opts.HTTPDo = c.Do
	}
	if opts.Dial == nil {
		opts.Dial = net.DialTimeout
	}
	base := strings.TrimRight(opts.LoginBaseURL, "/")

	// ① 注册（重复注册视为已存在，不阻断后续流程）
	if err := opts.register(ctx, base); err != nil {
		return nil, err
	}
	// ② 登录，拿到与加载玩家数据的 game 同组的 gate 地址
	data, err := opts.login(ctx, base)
	if err != nil {
		return nil, err
	}
	opts.Log.Info("登录成功", "player_id", data.PlayerID, "gateway", data.Gateway,
		"group", data.Group, "game", data.GameInstance, "epoch", data.Epoch)

	res := &Result{
		PlayerID: data.PlayerID, Token: data.Token, Gateway: data.Gateway,
		Group: data.Group, GameInstance: data.GameInstance, Epoch: data.Epoch,
	}

	// ③ 连接 gate（TCP 专线，帧格式与 C++ gb::MessageStream 一致）
	conn, err := opts.Dial("tcp", data.Gateway, opts.Timeout)
	if err != nil {
		return nil, fmt.Errorf("连接 gate %s 失败: %w", data.Gateway, err)
	}
	defer conn.Close()
	if deadline, ok := ctx.Deadline(); ok {
		_ = conn.SetDeadline(deadline)
	} else {
		_ = conn.SetDeadline(time.Now().Add(opts.Timeout * time.Duration(len(opts.Messages)+2)))
	}

	// ④ 协议层 ping/pong（gate 的 IO 轻量路径秒回）
	if err := opts.pingPong(conn, data.PlayerID); err != nil {
		return nil, err
	}
	res.PongReceived = true

	// ⑤ 逐条发客户端消息，校验 gate → game → gate 的 echo 回包
	for i, payload := range opts.Messages {
		seq := uint64(i + 1)
		if err := opts.sendAndVerifyEcho(conn, data.PlayerID, data.Token, seq, payload); err != nil {
			return nil, err
		}
		res.Echoes = append(res.Echoes, payload)
		opts.Log.Info("echo 通过", "seq", seq, "payload", payload)
	}
	return res, nil
}

func (o Options) post(ctx context.Context, url string, payload interface{}) ([]byte, int, error) {
	body, err := json.Marshal(payload)
	if err != nil {
		return nil, 0, err
	}
	req, err := http.NewRequestWithContext(ctx, http.MethodPost, url, bytes.NewReader(body))
	if err != nil {
		return nil, 0, err
	}
	req.Header.Set("Content-Type", "application/json")
	resp, err := o.HTTPDo(req)
	if err != nil {
		return nil, 0, err
	}
	defer resp.Body.Close()
	out, err := io.ReadAll(io.LimitReader(resp.Body, 64*1024))
	return out, resp.StatusCode, err
}

func (o Options) register(ctx context.Context, base string) error {
	body, status, err := o.post(ctx, base+"/api/register",
		map[string]string{"username": o.Username, "password": o.Password})
	if err != nil {
		return fmt.Errorf("注册请求失败: %w", err)
	}
	if status == http.StatusConflict {
		o.Log.Info("账号已存在，继续登录", "username", o.Username)
		return nil
	}
	if status != http.StatusOK {
		return fmt.Errorf("注册失败 status=%d body=%s", status, body)
	}
	return nil
}

func (o Options) login(ctx context.Context, base string) (*LoginData, error) {
	body, status, err := o.post(ctx, base+"/api/login",
		map[string]string{"username": o.Username, "password": o.Password})
	if err != nil {
		return nil, fmt.Errorf("登录请求失败: %w", err)
	}
	if status != http.StatusOK {
		return nil, fmt.Errorf("登录 HTTP 状态 %d: %s", status, body)
	}
	return ParseLoginResponse(body)
}

func (o Options) pingPong(conn net.Conn, playerID uint64) error {
	ping := &msgpb.Ping{TimestampMs: uint64(time.Now().UnixMilli())}
	body, err := proto.Marshal(ping)
	if err != nil {
		return err
	}
	if err := tcpframe.WriteFrame(conn,
		clientMeta(msgids.TypeHeartbeatPing, playerID, 0), body); err != nil {
		return fmt.Errorf("发送 ping 失败: %w", err)
	}
	meta, resp, err := tcpframe.ReadFrame(conn)
	if err != nil {
		return fmt.Errorf("读取 pong 失败: %w", err)
	}
	if meta.Type != msgids.TypeHeartbeatPong {
		return fmt.Errorf("期望 pong type=%d，实际 %d", msgids.TypeHeartbeatPong, meta.Type)
	}
	var pong msgpb.Pong
	if err := proto.Unmarshal(resp, &pong); err != nil {
		return fmt.Errorf("解析 pong 失败: %w", err)
	}
	if pong.GetTimestampMs() != ping.GetTimestampMs() {
		return fmt.Errorf("pong 时间戳不匹配: got %d want %d",
			pong.GetTimestampMs(), ping.GetTimestampMs())
	}
	return nil
}

func (o Options) sendAndVerifyEcho(conn net.Conn, playerID uint64, token string, sequence uint64, payload string) error {
	msg := &msgpb.ClientMessage{PlayerId: playerID, Payload: payload, Sequence: sequence, Token: token}
	body, err := proto.Marshal(msg)
	if err != nil {
		return err
	}
	if err := tcpframe.WriteFrame(conn,
		clientMeta(msgids.TypeGameClientMsg, playerID, sequence), body); err != nil {
		return fmt.Errorf("发送 ClientMessage 失败: %w", err)
	}
	meta, resp, err := tcpframe.ReadFrame(conn)
	if err != nil {
		return fmt.Errorf("读取 echo 失败: %w", err)
	}
	return VerifyEcho(meta, resp, playerID, sequence, payload)
}

// VerifyEcho 校验 game 回包（纯函数，供单测与 Run 共用）。
func VerifyEcho(meta protocol.Meta, body []byte, playerID, sequence uint64, payload string) error {
	if meta.Type != msgids.TypeGameClientEcho {
		return fmt.Errorf("期望 echo type=%d，实际 %d", msgids.TypeGameClientEcho, meta.Type)
	}
	var echo msgpb.EchoMessage
	if err := proto.Unmarshal(body, &echo); err != nil {
		return fmt.Errorf("解析 EchoMessage 失败: %w", err)
	}
	if echo.GetPlayerId() != playerID {
		return fmt.Errorf("echo player_id=%d，期望 %d", echo.GetPlayerId(), playerID)
	}
	if echo.GetSequence() != sequence {
		return fmt.Errorf("echo sequence=%d，期望 %d", echo.GetSequence(), sequence)
	}
	if echo.GetPayload() != payload {
		return fmt.Errorf("echo payload=%q，期望 %q", echo.GetPayload(), payload)
	}
	return nil
}
