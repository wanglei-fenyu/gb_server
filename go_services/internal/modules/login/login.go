// Package login 提供面向客户端的 HTTP 注册 / 登录入口。
//
// 本模块不接触数据库，也不自己决定玩家落在哪台 game：
//   - 注册 / 校验密码：NATS 请求 C++ db_server 的 gb.auth.{register,login}
//   - 首次登录选址：NATS 请求 db 的 gb.player.route.pick（一致性 hash + 组内最闲）
//   - 玩家登录：NATS 请求目标 game 的 gb.game.<group>.<instance>.player.login，
//     game 负责加载玩家数据、写花名册、选同组 gate，并把 gate 地址返回
//
// 编排逻辑（doRegister / doLogin）只依赖 Caller 接口，可脱离 NATS/HTTP 单测。
package login

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log/slog"
	"net/http"
	"time"

	"gbserver/go_services/internal/common/httpapi"
	"gbserver/go_services/internal/common/module"
	"gbserver/go_services/internal/common/msgids"
	"gbserver/go_services/internal/common/protocol"
	msgpb "gbserver/go_services/protobuf"
	"google.golang.org/protobuf/proto"
)

const (
	maxBodyBytes   = 8192
	maxUsernameLen = 64
	maxPasswordLen = 256
)

// Caller 是 login 需要的唯一外部能力：一次带 Meta 的 NATS 请求。
// *natsclient.Client 天然满足该接口；单测注入 fake 即可覆盖整条流程。
type Caller interface {
	Call(ctx context.Context, subject string, msgType uint32, body []byte) (protocol.Meta, []byte, error)
}

// Module 是登录业务模块。
type Module struct {
	log     *slog.Logger
	calls   Caller
	timeout time.Duration
}

// New 返回模块工厂，供 cmd/login 的 lifecycle.Run 使用。
func New() module.Module { return &Module{} }

func (m *Module) Name() string { return "login" }

// Init 注册 POST /api/register 与 POST /api/login。
func (m *Module) Init(deps module.Deps) error {
	if deps.Nats == nil {
		return errors.New("login: NATS 客户端未注入")
	}
	m.log = deps.Log.With("component", "login")
	m.calls = deps.Nats
	m.timeout = deps.Config.RequestTimeout
	if m.timeout <= 0 {
		m.timeout = 2 * time.Second
	}
	mux := deps.HTTP.Mux()
	mux.HandleFunc("POST /api/register", m.handleRegister)
	mux.HandleFunc("POST /api/login", m.handleLogin)
	return nil
}

type credentials struct {
	Username string `json:"username"`
	Password string `json:"password"`
}

// loginResult 是登录成功后返回给客户端的连接凭据。
type loginResult struct {
	PlayerID     uint64 `json:"player_id"`
	Token        string `json:"token"`
	Gateway      string `json:"gateway"`
	Group        int32  `json:"group"`
	GameInstance int32  `json:"game_instance"`
	Epoch        uint64 `json:"epoch"`
	ExpiresIn    int64  `json:"expires_in"`
}

const sessionTTLSec = 86400

type envelope struct {
	Code int         `json:"code"`
	Msg  string      `json:"msg"`
	Data interface{} `json:"data,omitempty"`
}

func writeOK(w http.ResponseWriter, data interface{}) {
	w.Header().Set("Content-Type", "application/json")
	_ = json.NewEncoder(w).Encode(envelope{Code: 0, Msg: "ok", Data: data})
}

// readCredentials 只接受 JSON 请求体（避免口令进入 query/访问日志）。
func readCredentials(w http.ResponseWriter, r *http.Request) (credentials, bool) {
	body, err := io.ReadAll(http.MaxBytesReader(w, r.Body, maxBodyBytes))
	if err != nil {
		var maxErr *http.MaxBytesError
		if errors.As(err, &maxErr) {
			httpapi.WriteError(w, http.StatusRequestEntityTooLarge, "请求体过大")
			return credentials{}, false
		}
		httpapi.WriteError(w, http.StatusBadRequest, "读取请求体失败")
		return credentials{}, false
	}
	var cred credentials
	if err := json.Unmarshal(body, &cred); err != nil {
		httpapi.WriteError(w, http.StatusBadRequest, "invalid request")
		return credentials{}, false
	}
	if cred.Username == "" || cred.Password == "" ||
		len(cred.Username) > maxUsernameLen || len(cred.Password) > maxPasswordLen {
		httpapi.WriteError(w, http.StatusUnauthorized, "invalid credentials")
		return credentials{}, false
	}
	return cred, true
}

// call 把 proto 请求序列化后发出，并把响应反序列化进 out。
func (m *Module) call(ctx context.Context, subject string, msgType uint32,
	req proto.Message, out proto.Message) error {
	body, err := proto.Marshal(req)
	if err != nil {
		return fmt.Errorf("序列化 %s 请求失败: %w", subject, err)
	}
	_, resp, err := m.calls.Call(ctx, subject, msgType, body)
	if err != nil {
		return fmt.Errorf("调用 %s 失败: %w", subject, err)
	}
	if err := proto.Unmarshal(resp, out); err != nil {
		return fmt.Errorf("解析 %s 响应失败: %w", subject, err)
	}
	return nil
}

// doRegister：login 向 db 发起注册请求，db 查重并创建账号，结果回到 login。
func (m *Module) doRegister(ctx context.Context, username, password string) (uint64, error) {
	var resp msgpb.RegisterResp
	if err := m.call(ctx, msgids.SubjectAuthRegister, msgids.TypeAuthRegister,
		&msgpb.RegisterReq{Username: username, Password: password}, &resp); err != nil {
		return 0, err
	}
	if resp.GetCode() != 0 {
		return 0, &flowError{status: http.StatusConflict, msg: resp.GetMessage()}
	}
	return resp.GetPlayerId(), nil
}

// doLogin 的四个阶段：验证 → 选址 → 玩家登录 → 组装客户端连接凭据。
func (m *Module) doLogin(ctx context.Context, username, password string) (*loginResult, error) {
	// ① 向 db 验证用户名密码
	var auth msgpb.LoginResp
	if err := m.call(ctx, msgids.SubjectAuthLogin, msgids.TypeAuthLogin,
		&msgpb.LoginReq{Username: username, Password: password}, &auth); err != nil {
		return nil, err
	}
	if auth.GetCode() != 0 {
		return nil, &flowError{status: http.StatusUnauthorized, msg: auth.GetMessage()}
	}
	playerID := auth.GetPlayerId()

	// ② 首次登录选址：db 的 route.pick 看花名册（sticky）或一致性 hash 挑最闲 game
	var pick msgpb.RouteReply
	if err := m.call(ctx, msgids.SubjectRoutePick, msgids.TypeRoutePick,
		&msgpb.RouteRequest{PlayerId: playerID, Username: username}, &pick); err != nil {
		return nil, err
	}
	if pick.GetCode() != 0 || pick.GetGameInstance() <= 0 || pick.GetGroup() <= 0 {
		return nil, &flowError{status: http.StatusServiceUnavailable, msg: "no game available"}
	}
	subject := msgids.PlayerLoginSubject(int(pick.GetGroup()), int(pick.GetGameInstance()))

	// ③ 通知被选中的 game：记录玩家 / 加载数据 / 选同组 gate / 写花名册
	var logged msgpb.PlayerLoginResp
	if err := m.call(ctx, subject, msgids.TypePlayerLogin,
		&msgpb.PlayerLoginReq{
			PlayerId: playerID,
			Username: username,
			Token:    auth.GetToken(),
			Epoch:    pick.GetEpoch(),
		}, &logged); err != nil {
		return nil, err
	}
	if logged.GetCode() != 0 || logged.GetGateAddr() == "" {
		return nil, &flowError{status: http.StatusServiceUnavailable, msg: "game login failed"}
	}

	// ④ 把 gate 地址返回客户端；该 gate 与加载玩家数据的 game 同组
	return &loginResult{
		PlayerID:     playerID,
		Token:        auth.GetToken(),
		Gateway:      logged.GetGateAddr(),
		Group:        logged.GetGroup(),
		GameInstance: logged.GetGameInstance(),
		Epoch:        logged.GetEpoch(),
		ExpiresIn:    sessionTTLSec,
	}, nil
}

// flowError 携带应返回给客户端的 HTTP 状态码与业务消息。
type flowError struct {
	status int
	msg    string
}

func (e *flowError) Error() string { return e.msg }

func (m *Module) handleRegister(w http.ResponseWriter, r *http.Request) {
	cred, ok := readCredentials(w, r)
	if !ok {
		return
	}
	ctx, cancel := context.WithTimeout(r.Context(), m.timeout)
	defer cancel()
	playerID, err := m.doRegister(ctx, cred.Username, cred.Password)
	if err != nil {
		m.writeFlowError(w, r, "注册", err)
		return
	}
	m.log.Info("注册完成", "username", cred.Username, "player_id", playerID)
	writeOK(w, map[string]interface{}{"player_id": playerID})
}

func (m *Module) handleLogin(w http.ResponseWriter, r *http.Request) {
	cred, ok := readCredentials(w, r)
	if !ok {
		return
	}
	ctx, cancel := context.WithTimeout(r.Context(), m.timeout)
	defer cancel()
	result, err := m.doLogin(ctx, cred.Username, cred.Password)
	if err != nil {
		m.writeFlowError(w, r, "登录", err)
		return
	}
	m.log.Info("登录完成", "username", cred.Username, "player_id", result.PlayerID,
		"gateway", result.Gateway, "group", result.Group, "game", result.GameInstance)
	writeOK(w, result)
}

func (m *Module) writeFlowError(w http.ResponseWriter, r *http.Request, op string, err error) {
	var fe *flowError
	if errors.As(err, &fe) {
		if fe.msg == "" {
			fe.msg = op + "失败"
		}
		httpapi.WriteError(w, fe.status, fe.msg)
		return
	}
	httpapi.WriteCallError(m.log, w, r, op, err)
}
