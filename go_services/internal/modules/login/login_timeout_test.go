// login_timeout_test.go — 登录超时 / 取消 / 回滚清理的定时语义测试。
//
// scriptedCaller 是尊重 ctx 的 fake：调用进入时记录 ctx 状态与 deadline，
// 已结束的 ctx 直接返回其错误；阻塞用例会等到单次调用超时并模拟 natsclient
// 把 deadline 映射为 ErrTimeout。
package login

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"net/http"
	"net/http/httptest"
	"strings"
	"sync"
	"testing"
	"time"

	"gbserver/go_services/internal/common/httpapi"
	"gbserver/go_services/internal/common/msgids"
	"gbserver/go_services/internal/common/natsclient"
	"gbserver/go_services/internal/common/protocol"
	msgpb "gbserver/go_services/protobuf"
	"google.golang.org/protobuf/proto"
)

type scriptedCall struct {
	subject     string
	msgType     uint32
	body        []byte
	ctxErr      error
	deadline    time.Time
	hasDeadline bool
}

type scriptedCaller struct {
	mu    sync.Mutex
	calls []scriptedCall
	serve func(ctx context.Context, subject string, msgType uint32, body []byte) ([]byte, error)
}

func (c *scriptedCaller) Call(ctx context.Context, subject string, msgType uint32, body []byte) (protocol.Meta, []byte, error) {
	rec := scriptedCall{
		subject: subject,
		msgType: msgType,
		body:    append([]byte(nil), body...),
		ctxErr:  ctx.Err(),
	}
	rec.deadline, rec.hasDeadline = ctx.Deadline()
	c.mu.Lock()
	c.calls = append(c.calls, rec)
	c.mu.Unlock()
	if err := ctx.Err(); err != nil {
		return protocol.Meta{}, nil, err
	}
	out, err := c.serve(ctx, subject, msgType, body)
	if err != nil {
		return protocol.Meta{}, nil, err
	}
	return protocol.Meta{Mode: protocol.ModeResponse}, out, nil
}

func (c *scriptedCaller) recorded() []scriptedCall {
	c.mu.Lock()
	defer c.mu.Unlock()
	out := make([]scriptedCall, len(c.calls))
	copy(out, c.calls)
	return out
}

// awaitCallTimeout 模拟 natsclient.Call：阻塞到 ctx 结束，并把 deadline 映射为 ErrTimeout。
func awaitCallTimeout(ctx context.Context) error {
	<-ctx.Done()
	if errors.Is(ctx.Err(), context.DeadlineExceeded) {
		return fmt.Errorf("请求超时: %w", natsclient.ErrTimeout)
	}
	return ctx.Err()
}

// newTestHandlerForModule 用指定 Module 实例挂 HTTP 路由（保留自定义 timeout/目录/logger）。
func newTestHandlerForModule(m *Module) http.Handler {
	api := httpapi.New(testLogger(), "login", nil)
	mux := api.Mux()
	mux.HandleFunc("POST /api/register", m.handleRegister)
	mux.HandleFunc("POST /api/login", m.handleLogin)
	return api.Handler()
}

// 复现旧缺陷场景：game 登录超时曾耗尽整个 handler ctx，导致回滚与重选拿不到可用 ctx。
// 现在单次调用超时后，回滚使用独立有界 ctx、重选/第二次 game 登录各自拿到新窗口。
func TestLoginTimeoutRollsBackAndRetriesWithFreshContexts(t *testing.T) {
	const callTimeout = 40 * time.Millisecond
	login1 := msgids.PlayerLoginSubject(1, 1)
	login2 := msgids.PlayerLoginSubject(1, 2)

	calls := &scriptedCaller{}
	calls.serve = func(ctx context.Context, subject string, msgType uint32, body []byte) ([]byte, error) {
		switch msgType {
		case msgids.TypeAuthLogin:
			return mustMarshal(t, &msgpb.LoginResp{Code: 0, PlayerId: 1001, Token: "tk"}), nil
		case msgids.TypeRoutePick:
			var req msgpb.RouteRequest
			if err := proto.Unmarshal(body, &req); err != nil {
				return nil, err
			}
			if req.GetExcludeGameInstance() == 0 {
				return mustMarshal(t, &msgpb.RouteReply{Code: 0, Group: 1, GameInstance: 1, Epoch: 7,
					Subject: msgids.SubjectForGame(1, 1)}), nil
			}
			return mustMarshal(t, &msgpb.RouteReply{Code: 0, Group: 1, GameInstance: 2, Epoch: 8,
				Subject: msgids.SubjectForGame(1, 2)}), nil
		case msgids.TypePlayerLogin:
			if subject == login1 {
				return nil, awaitCallTimeout(ctx)
			}
			return mustMarshal(t, &msgpb.PlayerLoginResp{Code: 0, PlayerId: 1001,
				GateAddr: "10.0.0.2:11402", Group: 1, GameInstance: 2, Epoch: 8}), nil
		case msgids.TypeRouteDel:
			return mustMarshal(t, &msgpb.RouteReply{Code: 0, Message: "ok"}), nil
		case msgids.TypeSessionActivate:
			return mustMarshal(t, &msgpb.SessionActivateResp{Code: 0, Message: "ok"}), nil
		default:
			return nil, fmt.Errorf("unexpected call %s type=%d", subject, msgType)
		}
	}

	m := &Module{log: testLogger(), calls: calls, timeout: callTimeout}
	handler := newTestHandlerForModule(m)
	rec := httptest.NewRecorder()
	start := time.Now()
	handler.ServeHTTP(rec, httptest.NewRequest(http.MethodPost, "/api/login",
		strings.NewReader(`{"username":"alice","password":"secret123"}`)))
	elapsed := time.Since(start)

	if rec.Code != http.StatusOK {
		t.Fatalf("status=%d body=%s", rec.Code, rec.Body.String())
	}
	var resp struct {
		Code int         `json:"code"`
		Data loginResult `json:"data"`
	}
	if err := json.Unmarshal(rec.Body.Bytes(), &resp); err != nil {
		t.Fatalf("解析响应失败: %v body=%s", err, rec.Body.String())
	}
	if resp.Code != 0 || resp.Data.GameInstance != 2 || resp.Data.Epoch != 8 ||
		resp.Data.Gateway != "10.0.0.2:11402" {
		t.Fatalf("登录结果错误: %+v body=%s", resp.Data, rec.Body.String())
	}
	// 一次 40ms 的单调用超时不应让整个登录请求拖到整体预算（6×40ms）之外。
	if elapsed > time.Second {
		t.Fatalf("登录耗时 %v，超时后应立即进入回滚/重选", elapsed)
	}

	got := calls.recorded()
	wantSubjects := []string{
		msgids.SubjectDbReq, msgids.SubjectDbReq, login1,
		msgids.SubjectDbReq, msgids.SubjectDbReq, login2,
		msgids.SubjectDbReq,
	}
	wantTypes := []uint32{
		msgids.TypeAuthLogin, msgids.TypeRoutePick, msgids.TypePlayerLogin,
		msgids.TypeRouteDel, msgids.TypeRoutePick, msgids.TypePlayerLogin,
		msgids.TypeSessionActivate,
	}
	if len(got) != len(wantTypes) {
		t.Fatalf("调用次数 = %d, want %d: %+v", len(got), len(wantTypes), got)
	}
	for i, c := range got {
		if c.subject != wantSubjects[i] || c.msgType != wantTypes[i] {
			t.Errorf("第 %d 次调用 = %s/%d, want %s/%d", i+1, c.subject, c.msgType,
				wantSubjects[i], wantTypes[i])
		}
		// 任何阶段进入时 ctx 都不应已经结束；否则说明复用了已耗尽的 ctx。
		if c.ctxErr != nil {
			t.Errorf("第 %d 次调用进入时 ctx 已结束: %v (%s/%d)", i+1, c.ctxErr, c.subject, c.msgType)
		}
		if !c.hasDeadline {
			t.Errorf("第 %d 次调用缺少超时 deadline (%s/%d)", i+1, c.subject, c.msgType)
		}
	}
	// 超时后的回滚 / 重选 / 第二次 game 登录拿到的是晚于超时调用到期时间的新窗口。
	if !got[3].deadline.After(got[2].deadline) {
		t.Errorf("回滚 deadline %v 未晚于超时调用 deadline %v", got[3].deadline, got[2].deadline)
	}
	if !got[4].deadline.After(got[2].deadline) {
		t.Errorf("重选 deadline %v 未晚于超时调用 deadline %v", got[4].deadline, got[2].deadline)
	}
	if !got[5].deadline.After(got[2].deadline) {
		t.Errorf("第二次 game 登录 deadline %v 未晚于超时调用 deadline %v", got[5].deadline, got[2].deadline)
	}

	var del msgpb.RouteRequest
	if err := proto.Unmarshal(got[3].body, &del); err != nil ||
		del.GetPlayerId() != 1001 || del.GetEpoch() != 7 {
		t.Fatalf("route.del 请求错误: %+v err=%v", &del, err)
	}
	var retryPick msgpb.RouteRequest
	if err := proto.Unmarshal(got[4].body, &retryPick); err != nil ||
		retryPick.GetPlayerId() != 1001 || retryPick.GetExcludeGameInstance() != 1 {
		t.Fatalf("重选请求错误: %+v err=%v", &retryPick, err)
	}
}

// 整体登录 ctx 已经过期后，回滚仍使用独立有界 ctx 执行；但后续重选必须尊重
// 上游 ctx 的取消（不会继续在过期 ctx 上反复尝试候选）。
func TestRollbackUsesFreshContextAfterLoginContextExpired(t *testing.T) {
	const callTimeout = 30 * time.Millisecond
	calls := &scriptedCaller{}
	calls.serve = func(ctx context.Context, subject string, msgType uint32, body []byte) ([]byte, error) {
		switch msgType {
		case msgids.TypeAuthLogin:
			return mustMarshal(t, &msgpb.LoginResp{Code: 0, PlayerId: 1001, Token: "tk"}), nil
		case msgids.TypeRoutePick:
			return mustMarshal(t, &msgpb.RouteReply{Code: 0, Group: 1, GameInstance: 1, Epoch: 7}), nil
		case msgids.TypePlayerLogin:
			return nil, awaitCallTimeout(ctx)
		case msgids.TypeRouteDel:
			return mustMarshal(t, &msgpb.RouteReply{Code: 0, Message: "ok"}), nil
		default:
			return nil, fmt.Errorf("unexpected call %s type=%d", subject, msgType)
		}
	}
	m := &Module{log: testLogger(), calls: calls, timeout: callTimeout}

	// 整体 ctx 只有 20ms：第一次 game 登录超时与整体到期同时发生。
	ctx, cancel := context.WithTimeout(context.Background(), 20*time.Millisecond)
	defer cancel()
	if _, err := m.doLogin(ctx, "alice", "secret123"); err == nil {
		t.Fatal("整体 ctx 过期后重选应失败")
	} else if !errors.Is(err, context.DeadlineExceeded) {
		t.Fatalf("错误应保留上游 deadline 语义，得到 %v", err)
	}

	got := calls.recorded()
	if len(got) != 5 {
		t.Fatalf("调用次数 = %d, want 5: %+v", len(got), got)
	}
	// 第 4 次是回滚：必须已经脱离父 ctx（进入时未取消）且有界。
	if got[3].msgType != msgids.TypeRouteDel || got[3].ctxErr != nil || !got[3].hasDeadline {
		t.Fatalf("过期请求的回滚应使用独立有界 ctx: %+v", got[3])
	}
	// 第 5 次是过期 ctx 上的重选：保留上游取消语义（进入时 ctx 已结束）。
	if got[4].msgType != msgids.TypeRoutePick || got[4].ctxErr == nil {
		t.Fatalf("过期后的重选应保留上游 ctx 取消语义: %+v", got[4])
	}
}

// detached 回滚仍有总预算：两个候选都无响应时最多尝试两个窗口后返回，不会无限挂起。
func TestRollbackRouteDetachedAndBounded(t *testing.T) {
	const callTimeout = 20 * time.Millisecond
	calls := &scriptedCaller{}
	calls.serve = func(ctx context.Context, subject string, msgType uint32, body []byte) ([]byte, error) {
		if msgType != msgids.TypeRouteDel {
			return nil, fmt.Errorf("unexpected call %s type=%d", subject, msgType)
		}
		return nil, awaitCallTimeout(ctx)
	}
	m := &Module{log: testLogger(), calls: calls, timeout: callTimeout,
		dbDir: newStaticDBDirectory(1, 2)}

	// 父 ctx 已取消：回滚必须仍然执行。
	parent, cancel := context.WithCancel(context.Background())
	cancel()
	start := time.Now()
	m.rollbackRoute(parent, 1, 7)
	elapsed := time.Since(start)

	got := calls.recorded()
	// player 1 在 [1,2] 上的顺序是 [2,1]（见 db_owner_test.go 固定向量）。
	wantSubjects := []string{"db.req.2", "db.req.1"}
	if len(got) != len(wantSubjects) {
		t.Fatalf("回滚尝试次数 = %d, want %d: %+v", len(got), len(wantSubjects), got)
	}
	for i, want := range wantSubjects {
		if got[i].subject != want || got[i].msgType != msgids.TypeRouteDel {
			t.Errorf("第 %d 次回滚 = %s/%d, want %s/%d", i+1, got[i].subject, got[i].msgType,
				want, msgids.TypeRouteDel)
		}
		if got[i].ctxErr != nil {
			t.Errorf("第 %d 次回滚进入时 ctx 已结束: %v", i+1, got[i].ctxErr)
		}
		if !got[i].hasDeadline {
			t.Errorf("第 %d 次回滚缺少 deadline", i+1)
		}
	}
	// 两个窗口各 20ms；总时长应有界（远小于 1s），且确实等过超时。
	if elapsed < callTimeout {
		t.Errorf("回滚耗时 %v，应至少等待一次单调用超时 %v", elapsed, callTimeout)
	}
	if elapsed > time.Second {
		t.Fatalf("detached 回滚耗时 %v，超时预算未生效", elapsed)
	}
}

func TestDoLoginHonorsCanceledContext(t *testing.T) {
	calls := &scriptedCaller{
		serve: func(context.Context, string, uint32, []byte) ([]byte, error) {
			t.Error("已取消的 ctx 不应真正发出下游请求")
			return nil, errors.New("should not be called")
		},
	}
	m := &Module{log: testLogger(), calls: calls, timeout: time.Second}
	ctx, cancel := context.WithCancel(context.Background())
	cancel()
	if _, err := m.doLogin(ctx, "alice", "secret123"); !errors.Is(err, context.Canceled) {
		t.Fatalf("err = %v, want context.Canceled", err)
	}
	got := calls.recorded()
	if len(got) != 1 || got[0].msgType != msgids.TypeAuthLogin || got[0].ctxErr == nil {
		t.Fatalf("取消后应只进入一次已取消的 auth.login 调用: %+v", got)
	}
}
