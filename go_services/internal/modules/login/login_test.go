// ============================================================================
// login 模块单测：用 fake Caller 覆盖「注册 → 登录 → 选址 → game 玩家登录」全链路，
// 不启动 NATS / HTTP 服务（HTTP handler 用 httptest）。
// ============================================================================
package login

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log/slog"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"
	"time"

	"gbserver/go_services/internal/common/httpapi"
	"gbserver/go_services/internal/common/module"
	"gbserver/go_services/internal/common/msgids"
	"gbserver/go_services/internal/common/natsclient"
	"gbserver/go_services/internal/common/protocol"
	msgpb "gbserver/go_services/protobuf"
	"google.golang.org/protobuf/proto"
)

type callRecord struct {
	subject string
	msgType uint32
	body    []byte
}

func (c callRecord) key() string { return callKey(c.subject, c.msgType) }

// db 的 7 个编号共用 db.req（client 层 wire 化为 <cluster>.db.req）：fake 按 (subject, msgType) 精确区分响应。
func callKey(subject string, msgType uint32) string {
	return fmt.Sprintf("%s#%d", subject, msgType)
}

type fakeCaller struct {
	replies  map[string][]byte
	replySeq map[string][][]byte
	errors   map[string]error
	calls    []callRecord
}

func (f *fakeCaller) Call(_ context.Context, subject string, msgType uint32, body []byte) (protocol.Meta, []byte, error) {
	f.calls = append(f.calls, callRecord{subject: subject, msgType: msgType, body: append([]byte(nil), body...)})
	key := callKey(subject, msgType)
	if err := f.errors[key]; err != nil {
		return protocol.Meta{}, nil, err
	}
	if seq := f.replySeq[key]; len(seq) > 0 {
		f.replySeq[key] = seq[1:]
		return protocol.Meta{Mode: protocol.ModeResponse}, seq[0], nil
	}
	out, ok := f.replies[key]
	if !ok {
		return protocol.Meta{}, nil, errors.New("unexpected call: " + key)
	}
	return protocol.Meta{Mode: protocol.ModeResponse}, out, nil
}

func mustMarshal(t *testing.T, m proto.Message) []byte {
	t.Helper()
	b, err := proto.Marshal(m)
	if err != nil {
		t.Fatal(err)
	}
	return b
}

func testLogger() *slog.Logger {
	return slog.New(slog.NewTextHandler(io.Discard, nil))
}

func newTestModule(caller Caller) *Module {
	return &Module{log: testLogger(), calls: caller, timeout: 2 * time.Second}
}

// newTestHandler 手动挂路由，避免测试依赖真实 NATS 客户端。
func newTestHandler(caller Caller) http.Handler {
	return newTestHandlerWithLimits(caller, rateLimits{})
}

func newTestHandlerWithLimits(caller Caller, limits rateLimits) http.Handler {
	api := httpapi.New(testLogger(), "login", nil)
	m := newTestModule(caller)
	m.rateLimits = limits
	mux := api.Mux()
	mux.HandleFunc("POST /api/register", m.handleRegister)
	mux.HandleFunc("POST /api/login", m.handleLogin)
	return api.Handler()
}

func TestInitRequiresNats(t *testing.T) {
	log := testLogger()
	api := httpapi.New(log, "login", nil)
	m := New()
	if err := m.Init(module.Deps{Log: log, HTTP: api}); err == nil {
		t.Fatal("期望缺少 NATS 客户端时报错")
	}
}

func TestDoRegister(t *testing.T) {
	f := &fakeCaller{replies: map[string][]byte{
		callKey(msgids.SubjectDbReq, msgids.TypeAuthRegister): mustMarshal(t, &msgpb.RegisterResp{Code: 0, Message: "ok", PlayerId: 1001}),
	}}
	m := newTestModule(f)
	id, err := m.doRegister(context.Background(), "alice", "secret")
	if err != nil || id != 1001 {
		t.Fatalf("doRegister = %d, %v", id, err)
	}
	if len(f.calls) != 1 || f.calls[0].key() != callKey(msgids.SubjectDbReq, msgids.TypeAuthRegister) ||
		f.calls[0].msgType != msgids.TypeAuthRegister {
		t.Fatalf("调用记录异常: %+v", f.calls)
	}
	var req msgpb.RegisterReq
	if err := proto.Unmarshal(f.calls[0].body, &req); err != nil {
		t.Fatal(err)
	}
	if req.GetUsername() != "alice" || req.GetPassword() != "secret" {
		t.Fatalf("注册请求体错误: %+v", &req)
	}
}

func TestDoRegisterRejected(t *testing.T) {
	f := &fakeCaller{replies: map[string][]byte{
		callKey(msgids.SubjectDbReq, msgids.TypeAuthRegister): mustMarshal(t, &msgpb.RegisterResp{Code: 1, Message: "username taken"}),
	}}
	m := newTestModule(f)
	_, err := m.doRegister(context.Background(), "alice", "secret")
	var fe *flowError
	if !errors.As(err, &fe) || fe.status != http.StatusConflict || fe.msg != "username taken" {
		t.Fatalf("期望 409 冲突，得到 %v", err)
	}
}

func TestDoLoginFullFlow(t *testing.T) {
	loginSubject := msgids.PlayerLoginSubject(1, 1)
	f := &fakeCaller{replies: map[string][]byte{
		callKey(msgids.SubjectDbReq, msgids.TypeAuthLogin): mustMarshal(t, &msgpb.LoginResp{Code: 0, PlayerId: 1001, Token: "tk-1"}),
		callKey(msgids.SubjectDbReq, msgids.TypeRoutePick): mustMarshal(t, &msgpb.RouteReply{
			Code: 0, Group: 1, GameInstance: 1, Epoch: 7, Subject: msgids.SubjectForGame(1, 1),
		}),
		callKey(loginSubject, msgids.TypePlayerLogin): mustMarshal(t, &msgpb.PlayerLoginResp{
			Code: 0, PlayerId: 1001, GateAddr: "127.0.0.1:11401", Group: 1, GameInstance: 1, Epoch: 7,
		}),
		callKey(msgids.SubjectDbReq, msgids.TypeSessionActivate): mustMarshal(t, &msgpb.SessionActivateResp{Code: 0, Message: "ok"}),
	}}
	m := newTestModule(f)
	res, err := m.doLogin(context.Background(), "alice", "secret")
	if err != nil {
		t.Fatal(err)
	}
	if res.PlayerID != 1001 || res.Gateway != "127.0.0.1:11401" || res.Token != "tk-1" ||
		res.Group != 1 || res.GameInstance != 1 || res.Epoch != 7 || res.ExpiresIn != sessionTTLSec {
		t.Fatalf("登录结果错误: %+v", res)
	}

	if len(f.calls) != 4 {
		t.Fatalf("期望 4 次调用，实际 %d: %+v", len(f.calls), f.calls)
	}
	wantSubjects := []string{callKey(msgids.SubjectDbReq, msgids.TypeAuthLogin), callKey(msgids.SubjectDbReq, msgids.TypeRoutePick),
		callKey(loginSubject, msgids.TypePlayerLogin), callKey(msgids.SubjectDbReq, msgids.TypeSessionActivate)}
	wantTypes := []uint32{msgids.TypeAuthLogin, msgids.TypeRoutePick, msgids.TypePlayerLogin, msgids.TypeSessionActivate}
	for i, c := range f.calls {
		if c.key() != wantSubjects[i] || c.msgType != wantTypes[i] {
			t.Errorf("第 %d 次调用 subject/type = %s/%d", i+1, c.subject, c.msgType)
		}
	}
	var pick msgpb.RouteRequest
	if err := proto.Unmarshal(f.calls[1].body, &pick); err != nil || pick.GetPlayerId() != 1001 {
		t.Fatalf("选址请求错误: %+v %v", &pick, err)
	}
	var pl msgpb.PlayerLoginReq
	if err := proto.Unmarshal(f.calls[2].body, &pl); err != nil {
		t.Fatal(err)
	}
	if pl.GetPlayerId() != 1001 || pl.GetUsername() != "alice" || pl.GetToken() != "tk-1" || pl.GetEpoch() != 7 {
		t.Fatalf("玩家登录请求错误: %+v", &pl)
	}
	var act msgpb.SessionActivateReq
	if err := proto.Unmarshal(f.calls[3].body, &act); err != nil {
		t.Fatal(err)
	}
	if act.GetPlayerId() != 1001 || act.GetUsername() != "alice" || act.GetToken() != "tk-1" ||
		act.GetEpoch() != 7 || act.GetGateAddr() != "127.0.0.1:11401" {
		t.Fatalf("会话激活请求错误: %+v", &act)
	}
}

func TestDoLoginActivationFailureRollsBackRoute(t *testing.T) {
	loginSubject := msgids.PlayerLoginSubject(1, 1)
	cases := []struct {
		name        string
		activateErr error
		activateRes *msgpb.SessionActivateResp
		wantStatus  int
	}{
		{
			name:        "route mismatch",
			activateRes: &msgpb.SessionActivateResp{Code: 1, Message: "route mismatch"},
			wantStatus:  http.StatusConflict,
		},
		{
			name:        "activate timeout",
			activateErr: natsclient.ErrTimeout,
			wantStatus:  http.StatusServiceUnavailable,
		},
		{
			name:        "activate internal error",
			activateRes: &msgpb.SessionActivateResp{Code: 2, Message: "internal error"},
			wantStatus:  http.StatusServiceUnavailable,
		},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			f := &fakeCaller{
				replies: map[string][]byte{
					callKey(msgids.SubjectDbReq, msgids.TypeAuthLogin): mustMarshal(t, &msgpb.LoginResp{Code: 0, PlayerId: 1001, Token: "tk"}),
					callKey(msgids.SubjectDbReq, msgids.TypeRoutePick): mustMarshal(t, &msgpb.RouteReply{
						Code: 0, Group: 1, GameInstance: 1, Epoch: 7, Subject: msgids.SubjectForGame(1, 1),
					}),
					callKey(loginSubject, msgids.TypePlayerLogin): mustMarshal(t, &msgpb.PlayerLoginResp{
						Code: 0, PlayerId: 1001, GateAddr: "127.0.0.1:11401", Group: 1, GameInstance: 1, Epoch: 7,
					}),
					callKey(msgids.SubjectDbReq, msgids.TypeRouteDel): mustMarshal(t, &msgpb.RouteReply{Code: 0, Message: "ok"}),
				},
				errors: map[string]error{},
			}
			actKey := callKey(msgids.SubjectDbReq, msgids.TypeSessionActivate)
			if tc.activateErr != nil {
				f.errors[actKey] = tc.activateErr
			} else {
				f.replies[actKey] = mustMarshal(t, tc.activateRes)
			}
			m := newTestModule(f)
			_, err := m.doLogin(context.Background(), "alice", "secret")
			var fe *flowError
			if !errors.As(err, &fe) || fe.status != tc.wantStatus {
				t.Fatalf("want status %d, got %v", tc.wantStatus, err)
			}
			// 激活失败必须按 epoch 回滚本次路由
			if len(f.calls) != 5 || f.calls[4].key() != callKey(msgids.SubjectDbReq, msgids.TypeRouteDel) {
				t.Fatalf("期望激活失败后回滚路由，实际调用: %+v", f.calls)
			}
			var del msgpb.RouteRequest
			if err := proto.Unmarshal(f.calls[4].body, &del); err != nil {
				t.Fatal(err)
			}
			if del.GetPlayerId() != 1001 || del.GetEpoch() != 7 {
				t.Fatalf("rollback route request: %+v", &del)
			}
		})
	}
}

func TestDoLoginFailureBranches(t *testing.T) {
	loginSubject := msgids.PlayerLoginSubject(1, 1)
	type tc struct {
		name    string
		replies map[string][]byte
		errs    map[string]error
		status  int
	}
	cases := []tc{
		{
			name: "bad credentials",
			replies: map[string][]byte{
				callKey(msgids.SubjectDbReq, msgids.TypeAuthLogin): mustMarshal(t, &msgpb.LoginResp{Code: 1, Message: "wrong password"}),
			},
			status: http.StatusUnauthorized,
		},
		{
			name: "no game available",
			replies: map[string][]byte{
				callKey(msgids.SubjectDbReq, msgids.TypeAuthLogin): mustMarshal(t, &msgpb.LoginResp{Code: 0, PlayerId: 1001, Token: "tk"}),
				callKey(msgids.SubjectDbReq, msgids.TypeRoutePick): mustMarshal(t, &msgpb.RouteReply{Code: 1, Message: "no node"}),
			},
			status: http.StatusServiceUnavailable,
		},
		{
			name: "game login failed",
			replies: map[string][]byte{
				callKey(msgids.SubjectDbReq, msgids.TypeAuthLogin): mustMarshal(t, &msgpb.LoginResp{Code: 0, PlayerId: 1001, Token: "tk"}),
				callKey(msgids.SubjectDbReq, msgids.TypeRoutePick): mustMarshal(t, &msgpb.RouteReply{Code: 0, Group: 1, GameInstance: 1, Epoch: 7}),
				callKey(loginSubject, msgids.TypePlayerLogin):      mustMarshal(t, &msgpb.PlayerLoginResp{Code: 3, Message: "load failed"}),
			},
			status: http.StatusServiceUnavailable,
		},
		{
			name:   "auth nats timeout",
			errs:   map[string]error{callKey(msgids.SubjectDbReq, msgids.TypeAuthLogin): natsclient.ErrTimeout},
			status: http.StatusGatewayTimeout,
		},
		{
			name: "pick no responders",
			replies: map[string][]byte{
				callKey(msgids.SubjectDbReq, msgids.TypeAuthLogin): mustMarshal(t, &msgpb.LoginResp{Code: 0, PlayerId: 1001, Token: "tk"}),
			},
			errs:   map[string]error{callKey(msgids.SubjectDbReq, msgids.TypeRoutePick): natsclient.ErrNoResponders},
			status: http.StatusServiceUnavailable,
		},
	}
	for _, c := range cases {
		t.Run(c.name, func(t *testing.T) {
			f := &fakeCaller{replies: c.replies, errors: c.errs}
			m := newTestModule(f)
			if _, err := m.doLogin(context.Background(), "alice", "secret"); err == nil {
				t.Fatal("期望失败")
			}
			// 通过 HTTP 层验证状态码映射（fake 的调用记录会累加，不影响断言）
			handler := newTestHandler(f)
			rec := httptest.NewRecorder()
			handler.ServeHTTP(rec, httptest.NewRequest(http.MethodPost, "/api/login",
				strings.NewReader(`{"username":"alice","password":"secret123"}`)))
			if rec.Code != c.status {
				t.Fatalf("status = %d, want %d, body=%s", rec.Code, c.status, rec.Body.String())
			}
		})
	}
}

func TestHTTPRegisterAndLogin(t *testing.T) {
	loginSubject := msgids.PlayerLoginSubject(2, 3)
	f := &fakeCaller{replies: map[string][]byte{
		callKey(msgids.SubjectDbReq, msgids.TypeAuthRegister):    mustMarshal(t, &msgpb.RegisterResp{Code: 0, PlayerId: 1001}),
		callKey(msgids.SubjectDbReq, msgids.TypeAuthLogin):       mustMarshal(t, &msgpb.LoginResp{Code: 0, PlayerId: 1001, Token: "tk"}),
		callKey(msgids.SubjectDbReq, msgids.TypeRoutePick):       mustMarshal(t, &msgpb.RouteReply{Code: 0, Group: 2, GameInstance: 3, Epoch: 9}),
		callKey(loginSubject, msgids.TypePlayerLogin):            mustMarshal(t, &msgpb.PlayerLoginResp{Code: 0, GateAddr: "10.0.0.1:11403", Group: 2, GameInstance: 3, Epoch: 9}),
		callKey(msgids.SubjectDbReq, msgids.TypeSessionActivate): mustMarshal(t, &msgpb.SessionActivateResp{Code: 0, Message: "ok"}),
	}}
	handler := newTestHandler(f)

	rec := httptest.NewRecorder()
	handler.ServeHTTP(rec, httptest.NewRequest(http.MethodPost, "/api/register",
		strings.NewReader(`{"username":"alice","password":"secret123"}`)))
	if rec.Code != http.StatusOK {
		t.Fatalf("register status=%d body=%s", rec.Code, rec.Body.String())
	}
	var reg struct {
		Code int `json:"code"`
		Data struct {
			PlayerID uint64 `json:"player_id"`
		} `json:"data"`
	}
	if err := json.Unmarshal(rec.Body.Bytes(), &reg); err != nil || reg.Code != 0 || reg.Data.PlayerID != 1001 {
		t.Fatalf("register response: %s", rec.Body.String())
	}

	rec = httptest.NewRecorder()
	handler.ServeHTTP(rec, httptest.NewRequest(http.MethodPost, "/api/login",
		strings.NewReader(`{"username":"alice","password":"secret123"}`)))
	if rec.Code != http.StatusOK {
		t.Fatalf("login status=%d body=%s", rec.Code, rec.Body.String())
	}
	var resp struct {
		Code int         `json:"code"`
		Data loginResult `json:"data"`
	}
	if err := json.Unmarshal(rec.Body.Bytes(), &resp); err != nil {
		t.Fatal(err)
	}
	if resp.Code != 0 || resp.Data.Gateway != "10.0.0.1:11403" || resp.Data.Group != 2 ||
		resp.Data.GameInstance != 3 || resp.Data.Epoch != 9 {
		t.Fatalf("login response: %s", rec.Body.String())
	}
}

func TestHTTPValidation(t *testing.T) {
	cases := []struct {
		name   string
		body   string
		status int
	}{
		{"invalid json", `{`, http.StatusBadRequest},
		{"empty username", `{"username":"","password":"secret123"}`, http.StatusUnauthorized},
		{"empty password", `{"username":"alice","password":""}`, http.StatusUnauthorized},
		{"username too short", `{"username":"ab","password":"secret123"}`, http.StatusUnauthorized},
		{"username too long", `{"username":"` + strings.Repeat("a", 33) + `","password":"secret123"}`, http.StatusUnauthorized},
		{"username bad chars", `{"username":"alice!","password":"secret123"}`, http.StatusUnauthorized},
		{"password too short", `{"username":"alice","password":"short"}`, http.StatusUnauthorized},
		{"password too long", `{"username":"alice","password":"` + strings.Repeat("x", 129) + `"}`, http.StatusUnauthorized},
		{"password control char", `{"username":"alice","password":"secret\u0001123"}`, http.StatusUnauthorized},
		{"body too large", `{"username":"alice","password":"` + strings.Repeat("x", 9000) + `"}`, http.StatusRequestEntityTooLarge},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			f := &fakeCaller{}
			handler := newTestHandler(f)
			rec := httptest.NewRecorder()
			handler.ServeHTTP(rec, httptest.NewRequest(http.MethodPost, "/api/login", strings.NewReader(tc.body)))
			if rec.Code != tc.status {
				t.Fatalf("status = %d, want %d, body = %s", rec.Code, tc.status, rec.Body.String())
			}
			if len(f.calls) != 0 {
				t.Fatal("非法请求不应触发下游调用")
			}
		})
	}
}

func TestDoLoginRetryAfterGameUnavailable(t *testing.T) {
	login1 := msgids.PlayerLoginSubject(1, 1)
	login2 := msgids.PlayerLoginSubject(1, 2)
	causes := []struct {
		name string
		err  error
	}{
		{"no responders", natsclient.ErrNoResponders},
		{"timeout", natsclient.ErrTimeout},
	}
	for _, cause := range causes {
		t.Run(cause.name, func(t *testing.T) {
			f := &fakeCaller{
				replies: map[string][]byte{
					callKey(msgids.SubjectDbReq, msgids.TypeAuthLogin): mustMarshal(t, &msgpb.LoginResp{Code: 0, PlayerId: 1001, Token: "tk"}),
					callKey(msgids.SubjectDbReq, msgids.TypeRouteDel):  mustMarshal(t, &msgpb.RouteReply{Code: 0, Message: "ok"}),
					callKey(login2, msgids.TypePlayerLogin): mustMarshal(t, &msgpb.PlayerLoginResp{
						Code: 0, PlayerId: 1001, GateAddr: "10.0.0.2:11402", Group: 1, GameInstance: 2, Epoch: 8,
					}),
					callKey(msgids.SubjectDbReq, msgids.TypeSessionActivate): mustMarshal(t, &msgpb.SessionActivateResp{Code: 0, Message: "ok"}),
				},
				replySeq: map[string][][]byte{
					callKey(msgids.SubjectDbReq, msgids.TypeRoutePick): {
						mustMarshal(t, &msgpb.RouteReply{Code: 0, Group: 1, GameInstance: 1, Epoch: 7,
							Subject: msgids.SubjectForGame(1, 1)}),
						mustMarshal(t, &msgpb.RouteReply{Code: 0, Group: 1, GameInstance: 2, Epoch: 8,
							Subject: msgids.SubjectForGame(1, 2)}),
					},
				},
				errors: map[string]error{callKey(login1, msgids.TypePlayerLogin): cause.err},
			}
			m := newTestModule(f)
			res, err := m.doLogin(context.Background(), "alice", "secret")
			if err != nil {
				t.Fatalf("重选后应登录成功，得到 %v", err)
			}
			if res.GameInstance != 2 || res.Group != 1 || res.Epoch != 8 ||
				res.Gateway != "10.0.0.2:11402" {
				t.Fatalf("登录结果错误: %+v", res)
			}
			wantSubjects := []string{
				callKey(msgids.SubjectDbReq, msgids.TypeAuthLogin), callKey(msgids.SubjectDbReq, msgids.TypeRoutePick), callKey(login1, msgids.TypePlayerLogin),
				callKey(msgids.SubjectDbReq, msgids.TypeRouteDel), callKey(msgids.SubjectDbReq, msgids.TypeRoutePick), callKey(login2, msgids.TypePlayerLogin),
				callKey(msgids.SubjectDbReq, msgids.TypeSessionActivate),
			}
			if len(f.calls) != len(wantSubjects) {
				t.Fatalf("调用次数 = %d, want %d: %+v", len(f.calls), len(wantSubjects), f.calls)
			}
			for i, want := range wantSubjects {
				if f.calls[i].key() != want {
					t.Errorf("第 %d 次调用 = %s, want %s", i+1, f.calls[i].subject, want)
				}
			}
			var delReq msgpb.RouteRequest
			if err := proto.Unmarshal(f.calls[3].body, &delReq); err != nil || delReq.GetPlayerId() != 1001 || delReq.GetEpoch() != 7 {
				t.Fatalf("route.del 请求错误: %+v %v", &delReq, err)
			}
			var retryPick msgpb.RouteRequest
			if err := proto.Unmarshal(f.calls[4].body, &retryPick); err != nil ||
				retryPick.GetPlayerId() != 1001 || retryPick.GetExcludeGameInstance() != 1 {
				t.Fatalf("重选请求错误: %+v %v", &retryPick, err)
			}
			var act msgpb.SessionActivateReq
			if err := proto.Unmarshal(f.calls[6].body, &act); err != nil || act.GetEpoch() != 8 || act.GetPlayerId() != 1001 {
				t.Fatalf("会话激活请求错误: %+v %v", &act, err)
			}
		})
	}
}

func TestDoLoginRetryExhausted(t *testing.T) {
	login1 := msgids.PlayerLoginSubject(1, 1)
	run := func(t *testing.T, secondPick *msgpb.RouteReply) {
		f := &fakeCaller{
			replies: map[string][]byte{
				callKey(msgids.SubjectDbReq, msgids.TypeAuthLogin): mustMarshal(t, &msgpb.LoginResp{Code: 0, PlayerId: 1001, Token: "tk"}),
				callKey(msgids.SubjectDbReq, msgids.TypeRouteDel):  mustMarshal(t, &msgpb.RouteReply{Code: 0, Message: "ok"}),
			},
			replySeq: map[string][][]byte{
				callKey(msgids.SubjectDbReq, msgids.TypeRoutePick): {
					mustMarshal(t, &msgpb.RouteReply{Code: 0, Group: 1, GameInstance: 1, Epoch: 7}),
					mustMarshal(t, secondPick),
				},
			},
			errors: map[string]error{callKey(login1, msgids.TypePlayerLogin): natsclient.ErrNoResponders},
		}
		m := newTestModule(f)
		_, err := m.doLogin(context.Background(), "alice", "secret")
		var fe *flowError
		if !errors.As(err, &fe) || fe.status != http.StatusServiceUnavailable {
			t.Fatalf("期望 503 no game available，得到 %v", err)
		}
		// auth.login + 首次 pick + game1 失败 + route.del + 第二次 pick，不再打第二次 game
		if len(f.calls) != 5 {
			t.Fatalf("调用次数 = %d, want 5: %+v", len(f.calls), f.calls)
		}
	}
	t.Run("no node left", func(t *testing.T) {
		run(t, &msgpb.RouteReply{Code: 1, Message: "no game available"})
	})
	t.Run("sticky returns failed instance", func(t *testing.T) {
		run(t, &msgpb.RouteReply{Code: 0, Group: 1, GameInstance: 1, Epoch: 7})
	})
}
