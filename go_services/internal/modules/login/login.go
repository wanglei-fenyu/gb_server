// Package login 提供面向客户端的 HTTP 注册 / 登录入口。
//
// 本模块不接触数据库，也不自己决定玩家落在哪台 game：
//   - 注册 / 校验密码：NATS 请求 C++ db_server 的 db.req（type 区分 auth.register / auth.login）
//   - 首次登录选址：NATS 请求 db 的 route.pick（一致性 hash + 组内最闲）；
//     按 player_id 的 rendezvous owner 定向到 db.req.<instance>，etcd 无 db 目录时回退 db.req 队列组
//   - 玩家登录：NATS 请求目标 game 的 game.<group>.<instance>.player.login，
//     game 负责加载玩家数据、写花名册、选同组 gate，并把 gate 地址返回
//
// 登录 handler 内每次下游调用有独立超时，整体预算按阶段数放大；回滚路由使用
// 脱离请求取消信号的独立有界 ctx，保证请求超时后仍能清理本次登录写入的路由。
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
	"sync"
	"time"

	"gbserver/go_services/internal/common/httpapi"
	"gbserver/go_services/internal/common/module"
	"gbserver/go_services/internal/common/msgids"
	"gbserver/go_services/internal/common/natsclient"
	"gbserver/go_services/internal/common/protocol"
	msgpb "gbserver/go_services/protobuf"
	"google.golang.org/protobuf/proto"
)

const (
	maxBodyBytes = 8192
	// 与 C++ 权威校验（gb.base.security credentials）保持一致：
	// 用户名 3..32（ASCII 字母/数字/下划线），密码 8..128 字节且不含控制字符。
	minUsernameLen = 3
	maxUsernameLen = 32
	minPasswordLen = 8
	maxPasswordLen = 128

	defaultRequestTimeout = 2 * time.Second
	// 一次登录最多覆盖 6 个下游调用窗口：验密、首次选址、game 登录、
	// 重选、第二次 game 登录、会话激活。每次调用独立限时，整体预算按窗口数放大，
	// 避免某一次超时直接耗尽后续阶段（仍受 HTTP 写超时 / 客户端取消约束）。
	loginBudgetCalls = 6
	// 回滚清理脱离请求 ctx，独立预算允许 2 个调用窗口（一个候选失败后还能切换下一个），
	// 同时保证 detached cleanup 不会无限挂起。
	rollbackBudgetCalls = 2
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

	// dbDir 是 etcd 中在线 db 实例的本地目录；nil 或为空时 route.* 回退 db.req 队列组。
	dbDir          *dbDirectory
	warnLegacyOnce sync.Once

	loginIPLimiter    *fixedWindowLimiter
	loginUserLimiter  *fixedWindowLimiter
	registerIPLimiter *fixedWindowLimiter
	rateLimits        rateLimits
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
		m.timeout = defaultRequestTimeout
	}
	if deps.Etcd != nil && deps.Config.Cluster != "" {
		dir := newDBDirectory(m.log, deps.Config.Cluster, deps.Etcd)
		listCtx, cancel := context.WithTimeout(context.Background(), m.callTimeout())
		err := dir.start(listCtx)
		cancel()
		if err != nil {
			m.log.Warn("db 目录初始化未完成，route.pick/route.del 暂回退 db.req", "err", err)
		}
		m.dbDir = dir
	}
	m.rateLimits = rateLimitsFromConfig(deps.Config.LoginRateLimit)
	mux := deps.HTTP.Mux()
	mux.HandleFunc("POST /api/register", m.handleRegister)
	mux.HandleFunc("POST /api/login", m.handleLogin)
	m.ensureLimiters()
	return nil
}

// Shutdown 释放 db 目录的 etcd watch（由 lifecycle 退出时调用）。
func (m *Module) Shutdown() {
	if m.dbDir != nil {
		m.dbDir.stop()
	}
}

var _ module.Shutdowner = (*Module)(nil)

// callTimeout 是单次下游 NATS 调用的超时；默认与旧契约一致为 2s。
func (m *Module) callTimeout() time.Duration {
	if m.timeout <= 0 {
		return defaultRequestTimeout
	}
	return m.timeout
}

// loginBudget 是登录 handler 的整体预算：覆盖全部阶段各自独立的调用窗口。
func (m *Module) loginBudget() time.Duration {
	return time.Duration(loginBudgetCalls) * m.callTimeout()
}

// rollbackBudget 是回滚清理的总预算（独立于请求 ctx，有界）。
func (m *Module) rollbackBudget() time.Duration {
	return time.Duration(rollbackBudgetCalls) * m.callTimeout()
}

// ensureLimiters 懒初始化限流器：测试可直接构造 &Module{} 而不走 Init。
func (m *Module) ensureLimiters() {
	if m.rateLimits == (rateLimits{}) {
		m.rateLimits = defaultRateLimits()
	}
	if m.loginIPLimiter == nil {
		m.loginIPLimiter = newFixedWindowLimiter(loginLimiterMaxKeys)
	}
	if m.loginUserLimiter == nil {
		m.loginUserLimiter = newFixedWindowLimiter(loginLimiterMaxKeys)
	}
	if m.registerIPLimiter == nil {
		m.registerIPLimiter = newFixedWindowLimiter(registerLimiterMaxKeys)
	}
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
	if !validCredentials(cred.Username, cred.Password) {
		httpapi.WriteError(w, http.StatusUnauthorized, "invalid credentials")
		return credentials{}, false
	}
	return cred, true
}

// validCredentials 与 C++ gb::security::ValidateUsername/ValidatePassword 规则一致。
func validCredentials(username, password string) bool {
	if len(username) < minUsernameLen || len(username) > maxUsernameLen {
		return false
	}
	for i := 0; i < len(username); i++ {
		c := username[i]
		ok := (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'
		if !ok {
			return false
		}
	}
	if len(password) < minPasswordLen || len(password) > maxPasswordLen {
		return false
	}
	for i := 0; i < len(password); i++ {
		c := password[i]
		if c < 0x20 || c == 0x7f {
			return false
		}
	}
	return true
}

// allowRate 按入口限流；被限流时写 429 并返回 false。
// 维度：登录=IP+用户名，注册=IP。db 侧鉴权仍是权威校验，这里只减少暴力尝试。
func (m *Module) allowRate(w http.ResponseWriter, r *http.Request, action string, username string) bool {
	m.ensureLimiters()
	ip := clientAddress(r.RemoteAddr)
	var ok bool
	switch action {
	case "login":
		limits := m.rateLimits
		ok = limits.loginIP.max <= 0 ||
			m.loginIPLimiter.allow("login:ip:"+ip, limits.loginIP.max, limits.loginIP.window)
		if ok && username != "" && limits.loginUser.max > 0 {
			ok = m.loginUserLimiter.allow("login:user:"+username, limits.loginUser.max, limits.loginUser.window)
		}
	case "register":
		limits := m.rateLimits
		ok = limits.registerIP.max <= 0 ||
			m.registerIPLimiter.allow("register:ip:"+ip, limits.registerIP.max, limits.registerIP.window)
	default:
		ok = true
	}
	if !ok {
		if m.log != nil {
			m.log.Warn("入口请求触发限流", "action", action, "ip", ip, "username", username)
		}
		httpapi.WriteError(w, http.StatusTooManyRequests, "too many requests, please retry later")
	}
	return ok
}

// call 把 proto 请求序列化后发出，并把响应反序列化进 out。
// 每次调用都从 ctx 派生独立的单次调用超时，某次超时不会耗尽整个登录 handler 的预算；
// 上游 ctx 被取消 / 到期时，派生 ctx 会随之结束，下游调用立即返回。
func (m *Module) call(ctx context.Context, subject string, msgType uint32,
	req proto.Message, out proto.Message) error {
	body, err := proto.Marshal(req)
	if err != nil {
		return fmt.Errorf("序列化 %s 请求失败: %w", subject, err)
	}
	callCtx, cancel := context.WithTimeout(ctx, m.callTimeout())
	defer cancel()
	_, resp, err := m.calls.Call(callCtx, subject, msgType, body)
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
	if err := m.call(ctx, msgids.SubjectDbReq, msgids.TypeAuthRegister,
		&msgpb.RegisterReq{Username: username, Password: password}, &resp); err != nil {
		return 0, err
	}
	if resp.GetCode() != 0 {
		return 0, &flowError{status: http.StatusConflict, msg: resp.GetMessage()}
	}
	return resp.GetPlayerId(), nil
}

// routeRetryable 判断目标 game 是否属于“节点不可达”类失败（可清路由重选）：
// 无响应者 / 超时说明请求没落到任何在线的 game；业务错误码（如加载失败）不算。
func routeRetryable(err error) bool {
	return errors.Is(err, natsclient.ErrNoResponders) || errors.Is(err, natsclient.ErrTimeout)
}

// routeSubjects 返回一次 route.pick / route.del 的候选 subject 顺序：
// db 目录可用时按 owner hash 生成 db.req.<instance> 定向 subject（首个为 owner，
// 后续为失败时的备选）；目录不可用 / 为空时回退 db.req 队列组，并只告警一次。
func (m *Module) routeSubjects(playerID uint64) []string {
	var instances []int
	if m.dbDir != nil {
		instances = m.dbDir.instances()
	}
	if len(instances) == 0 {
		m.warnLegacyOnce.Do(func() {
			reason := "etcd 未注入"
			if m.dbDir != nil {
				reason = m.dbDir.fallbackReason()
			}
			if m.log != nil {
				m.log.Warn("db 定向目录不可用，route.pick/route.del 回退到 db.req 队列组",
					"reason", reason)
			}
		})
		return []string{msgids.SubjectDbReq}
	}
	ranked := rankDbOwners(playerID, instances)
	subjects := make([]string, 0, len(ranked))
	for _, id := range ranked {
		if subject := msgids.InstanceSubject("db", "req", id); subject != "" {
			subjects = append(subjects, subject)
		}
	}
	if len(subjects) == 0 {
		return []string{msgids.SubjectDbReq}
	}
	return subjects
}

// pickRoute 向玩家所属 db 请求选址；exclude>0 时排除刚失败的游戏实例。
// 目录可用时按 owner 顺序尝试 db.req.<instance>：传输失败/超时换下一个候选，
// 已有可用响应（即使业务 code != 0）立即返回；目录为空时回退 db.req 队列组。
func (m *Module) pickRoute(ctx context.Context, playerID uint64, username string,
	exclude int) (*msgpb.RouteReply, error) {
	req := &msgpb.RouteRequest{
		PlayerId:            playerID,
		Username:            username,
		ExcludeGameInstance: int32(exclude),
	}
	var lastErr error
	for i, subject := range m.routeSubjects(playerID) {
		if i > 0 && ctx.Err() != nil {
			break
		}
		var pick msgpb.RouteReply
		if err := m.call(ctx, subject, msgids.TypeRoutePick, req, &pick); err != nil {
			lastErr = err
			continue
		}
		return &pick, nil
	}
	if lastErr == nil {
		lastErr = ctx.Err()
	}
	return nil, lastErr
}

// loginPlayer 通知选中的 game 实例完成玩家登录（记录玩家 / 加载数据 / 选 gate / 写花名册）。
func (m *Module) loginPlayer(ctx context.Context, playerID uint64, username, token string,
	pick *msgpb.RouteReply) (*msgpb.PlayerLoginResp, error) {
	subject := msgids.PlayerLoginSubject(int(pick.GetGroup()), int(pick.GetGameInstance()))
	var logged msgpb.PlayerLoginResp
	if err := m.call(ctx, subject, msgids.TypePlayerLogin, &msgpb.PlayerLoginReq{
		PlayerId: playerID,
		Username: username,
		Token:    token,
		Epoch:    pick.GetEpoch(),
	}, &logged); err != nil {
		return nil, err
	}
	return &logged, nil
}

// activateSession 登录链最后一步：整条链路（验密 → 选路 → game 就绪并写路由）成功后才在 db
// 激活会话（写 session + 切换 session_user），此前的任何失败都不会作废旧会话。
func (m *Module) activateSession(ctx context.Context, playerID uint64, username, token, gateAddr string, epoch uint64) error {
	var resp msgpb.SessionActivateResp
	if err := m.call(ctx, msgids.SubjectDbReq, msgids.TypeSessionActivate, &msgpb.SessionActivateReq{
		Token:    token,
		PlayerId: playerID,
		Username: username,
		Epoch:    epoch,
		GateAddr: gateAddr,
	}, &resp); err != nil {
		return &flowError{status: http.StatusServiceUnavailable, msg: "session activation failed"}
	}
	switch resp.GetCode() {
	case 0:
		return nil
	case 1:
		// 路由已不是本次登录写的路由（被并发的新登录覆盖或已回滚）：让客户端重试，不覆盖新会话。
		return &flowError{status: http.StatusConflict, msg: "login superseded by a newer login, please retry"}
	default:
		return &flowError{status: http.StatusServiceUnavailable, msg: "session activation failed"}
	}
}

// rollbackRoute 尽力删除本次登录尝试对应的路由；按 epoch 条件删除，不误删并发新登录写入的路由。
// 使用脱离请求取消信号、但有独立总预算的 ctx：请求超时或客户端断开后仍会执行清理，
// 同时不会让 detached cleanup 无限挂起。候选顺序与 route.pick 一致（owner 优先）。
func (m *Module) rollbackRoute(ctx context.Context, playerID, epoch uint64) {
	cleanCtx, cancel := context.WithTimeout(context.WithoutCancel(ctx), m.rollbackBudget())
	defer cancel()
	req := &msgpb.RouteRequest{PlayerId: playerID, Epoch: epoch}
	var lastErr error
	for i, subject := range m.routeSubjects(playerID) {
		if i > 0 && cleanCtx.Err() != nil {
			break
		}
		var delResp msgpb.RouteReply
		if derr := m.call(cleanCtx, subject, msgids.TypeRouteDel, req, &delResp); derr != nil {
			lastErr = derr
			continue
		}
		lastErr = nil
		break
	}
	if lastErr != nil && m.log != nil {
		m.log.Warn("回滚路由失败（忽略，由 TTL / 下次登录覆盖兜底）",
			"player_id", playerID, "epoch", epoch, "err", lastErr)
	}
}

// doLogin 的四个阶段：验证 → 选址 → 玩家登录 → 组装客户端连接凭据。
// 若目标 game 超时 / 503 无响应者（实例挂了或刚重启），清掉共享花名册里
// 的旧路由并重新选一次（最多一次），避免玩家被路由表钉死在死实例上。
// 连接凭据只有在会话激活成功后才返回；激活前旧会话始终保持有效。
func (m *Module) doLogin(ctx context.Context, username, password string) (*loginResult, error) {
	// ① 向 db 验证用户名密码
	var auth msgpb.LoginResp
	if err := m.call(ctx, msgids.SubjectDbReq, msgids.TypeAuthLogin,
		&msgpb.LoginReq{Username: username, Password: password}, &auth); err != nil {
		return nil, err
	}
	if auth.GetCode() != 0 {
		return nil, &flowError{status: http.StatusUnauthorized, msg: auth.GetMessage()}
	}
	playerID := auth.GetPlayerId()

	// ② 首次登录选址：db 的 route.pick 看花名册（sticky）或一致性 hash 挑最闲 game
	pick, err := m.pickRoute(ctx, playerID, username, 0)
	if err != nil {
		return nil, err
	}
	if pick.GetCode() != 0 || pick.GetGameInstance() <= 0 || pick.GetGroup() <= 0 {
		return nil, &flowError{status: http.StatusServiceUnavailable, msg: "no game available"}
	}

	// ③ 通知被选中的 game：记录玩家 / 加载数据 / 选同组 gate / 写花名册
	logged, err := m.loginPlayer(ctx, playerID, username, auth.GetToken(), pick)
	if err != nil && routeRetryable(err) {
		failedInstance := pick.GetGameInstance()
		failedGroup := pick.GetGroup()
		m.log.Warn("目标 game 不可达，清理旧路由后重选",
			"player_id", playerID, "group", failedGroup, "game", failedInstance, "err", err)

		// 清掉本次尝试的路由（按 epoch 条件删除，不会误删并发新登录的路由）；
		// 失败不阻断，下文 pick 带 exclude 兜底。
		m.rollbackRoute(ctx, playerID, pick.GetEpoch())

		retryPick, perr := m.pickRoute(ctx, playerID, username, int(failedInstance))
		if perr != nil {
			return nil, perr
		}
		if retryPick.GetCode() != 0 || retryPick.GetGameInstance() <= 0 || retryPick.GetGroup() <= 0 {
			return nil, &flowError{status: http.StatusServiceUnavailable, msg: "no game available"}
		}
		if retryPick.GetGroup() == failedGroup && retryPick.GetGameInstance() == failedInstance {
			return nil, &flowError{status: http.StatusServiceUnavailable, msg: "no game available"}
		}

		pick = retryPick
		logged, err = m.loginPlayer(ctx, playerID, username, auth.GetToken(), pick)
	}
	if err != nil {
		return nil, err
	}
	if logged.GetCode() != 0 || logged.GetGateAddr() == "" {
		return nil, &flowError{status: http.StatusServiceUnavailable, msg: "game login failed"}
	}

	epoch := logged.GetEpoch()
	if epoch == 0 {
		epoch = pick.GetEpoch()
	}
	// ④ 激活会话：整条链路就绪后才切换 session / session_user；失败回滚本次路由并保留旧会话。
	if err := m.activateSession(ctx, playerID, username, auth.GetToken(), logged.GetGateAddr(), epoch); err != nil {
		m.rollbackRoute(ctx, playerID, epoch)
		return nil, err
	}

	// ⑤ 把 gate 地址返回客户端；该 gate 与加载玩家数据的 game 同组
	return &loginResult{
		PlayerID:     playerID,
		Token:        auth.GetToken(),
		Gateway:      logged.GetGateAddr(),
		Group:        logged.GetGroup(),
		GameInstance: logged.GetGameInstance(),
		Epoch:        epoch,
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
	if !m.allowRate(w, r, "register", cred.Username) {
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
	if !m.allowRate(w, r, "login", cred.Username) {
		return
	}
	ctx, cancel := context.WithTimeout(r.Context(), m.loginBudget())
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
