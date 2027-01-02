// login_routing_test.go — route.pick / route.del 的 db owner 定向、候选 failover 与成员变更测试。
package login

import (
	"context"
	"fmt"
	"net/http"
	"net/http/httptest"
	"reflect"
	"sort"
	"strings"
	"testing"
	"time"

	"gbserver/go_services/internal/common/config"
	"gbserver/go_services/internal/common/etcdclient"
	"gbserver/go_services/internal/common/httpapi"
	"gbserver/go_services/internal/common/module"
	"gbserver/go_services/internal/common/msgids"
	"gbserver/go_services/internal/common/natsclient"
	msgpb "gbserver/go_services/protobuf"
	"google.golang.org/protobuf/proto"
)

// 未注入 etcd 时 Init 不应报错，route.pick/route.del 回退 db.req 队列组。
func TestInitWithoutEtcdFallsBackToLegacyQueue(t *testing.T) {
	log := testLogger()
	api := httpapi.New(log, "login", nil)
	m := &Module{}
	err := m.Init(module.Deps{
		Log:    log,
		Config: config.Config{Cluster: "win_dev", RequestTimeout: time.Second},
		Nats:   new(natsclient.Client), // Init 只保存引用，本测试不发起调用
		HTTP:   api,
	})
	if err != nil {
		t.Fatalf("Init: %v", err)
	}
	if m.dbDir != nil {
		t.Fatal("未注入 etcd 时不应创建 db 目录")
	}
	if got := m.routeSubjects(1); !reflect.DeepEqual(got, []string{msgids.SubjectDbReq}) {
		t.Fatalf("routeSubjects = %v, want [db.req]", got)
	}
	if m.loginBudget() < 2*m.callTimeout() {
		t.Errorf("登录整体预算 %v 应覆盖多个单次调用超时 %v", m.loginBudget(), m.callTimeout())
	}
	if got := m.rollbackBudget(); got <= 0 || got > m.loginBudget() {
		t.Errorf("回滚预算 %v 应为正且不超过登录整体预算 %v", got, m.loginBudget())
	}
}

// auth.register 仍走 db.req 队列组，即使 db 目录可用也不做 owner 定向。
func TestRegisterStaysOnDbReqQueueWithDirectory(t *testing.T) {
	calls := &scriptedCaller{}
	calls.serve = func(ctx context.Context, subject string, msgType uint32, body []byte) ([]byte, error) {
		if msgType != msgids.TypeAuthRegister || subject != msgids.SubjectDbReq {
			return nil, fmt.Errorf("unexpected call %s type=%d", subject, msgType)
		}
		return mustMarshal(t, &msgpb.RegisterResp{Code: 0, Message: "ok", PlayerId: 1001}), nil
	}
	m := &Module{log: testLogger(), calls: calls, timeout: time.Second, dbDir: newStaticDBDirectory(1, 2, 3)}
	id, err := m.doRegister(context.Background(), "alice", "secret123")
	if err != nil || id != 1001 {
		t.Fatalf("doRegister = %d, %v", id, err)
	}
	got := calls.recorded()
	if len(got) != 1 || got[0].subject != msgids.SubjectDbReq || got[0].msgType != msgids.TypeAuthRegister {
		t.Fatalf("auth.register 应走 db.req 队列组: %+v", got)
	}
}

// 玩家 123456789 在 db 实例 [1,2,3] 上的 owner 是 2（固定向量 [2,1,3]）。
// route.pick 与回滚 route.del 都发 db.req.2；auth.login / session.activate 仍走 db.req。
func TestLoginRoutePickAndRollbackTargetDbOwner(t *testing.T) {
	login1 := msgids.PlayerLoginSubject(1, 1)
	login2 := msgids.PlayerLoginSubject(1, 2)
	calls := &scriptedCaller{}
	calls.serve = func(ctx context.Context, subject string, msgType uint32, body []byte) ([]byte, error) {
		switch msgType {
		case msgids.TypeAuthLogin:
			return mustMarshal(t, &msgpb.LoginResp{Code: 0, PlayerId: 123456789, Token: "tk"}), nil
		case msgids.TypeRoutePick:
			var req msgpb.RouteRequest
			if err := proto.Unmarshal(body, &req); err != nil {
				return nil, err
			}
			if req.GetExcludeGameInstance() == 0 {
				return mustMarshal(t, &msgpb.RouteReply{Code: 0, Group: 1, GameInstance: 1, Epoch: 7}), nil
			}
			return mustMarshal(t, &msgpb.RouteReply{Code: 0, Group: 1, GameInstance: 2, Epoch: 8}), nil
		case msgids.TypePlayerLogin:
			if subject == login1 {
				return nil, natsclient.ErrNoResponders
			}
			return mustMarshal(t, &msgpb.PlayerLoginResp{Code: 0, PlayerId: 123456789,
				GateAddr: "10.0.0.2:11402", Group: 1, GameInstance: 2, Epoch: 8}), nil
		case msgids.TypeRouteDel:
			return mustMarshal(t, &msgpb.RouteReply{Code: 0, Message: "ok"}), nil
		case msgids.TypeSessionActivate:
			return mustMarshal(t, &msgpb.SessionActivateResp{Code: 0, Message: "ok"}), nil
		default:
			return nil, fmt.Errorf("unexpected call %s type=%d", subject, msgType)
		}
	}
	log, buf := newBufferedLogger()
	m := &Module{log: log, calls: calls, timeout: time.Second, dbDir: newStaticDBDirectory(1, 2, 3)}

	res, err := m.doLogin(context.Background(), "alice", "secret123")
	if err != nil {
		t.Fatalf("doLogin: %v", err)
	}
	if res.GameInstance != 2 || res.Epoch != 8 || res.Gateway != "10.0.0.2:11402" {
		t.Fatalf("登录结果错误: %+v", res)
	}
	got := calls.recorded()
	wantSubjects := []string{
		msgids.SubjectDbReq, "db.req.2", login1,
		"db.req.2", "db.req.2", login2,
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
		if c.ctxErr != nil || !c.hasDeadline {
			t.Errorf("第 %d 次调用 ctx 异常: ctxErr=%v hasDeadline=%v", i+1, c.ctxErr, c.hasDeadline)
		}
	}
	if strings.Contains(buf.String(), "回退到 db.req") {
		t.Errorf("目录可用时不应告警回退: %s", buf.String())
	}

	var del msgpb.RouteRequest
	if err := proto.Unmarshal(got[3].body, &del); err != nil ||
		del.GetPlayerId() != 123456789 || del.GetEpoch() != 7 {
		t.Fatalf("route.del 请求错误: %+v err=%v", &del, err)
	}
	var retryPick msgpb.RouteRequest
	if err := proto.Unmarshal(got[4].body, &retryPick); err != nil ||
		retryPick.GetExcludeGameInstance() != 1 {
		t.Fatalf("重选请求错误: %+v err=%v", &retryPick, err)
	}
}

// owner db 无响应 / 超时：route.pick 在本次调用内按 owner 顺序换下一个候选。
// 玩家 1 在 db 实例 [1,2,3] 上的顺序是 [2,1,3]（固定向量），因此 2 失败后落到 1。
func TestRoutePickFailsOverAcrossDbCandidates(t *testing.T) {
	causes := []struct {
		name    string
		timeout bool
		err     error
	}{
		{"no responders", false, natsclient.ErrNoResponders},
		{"timeout", true, nil},
	}
	for _, cause := range causes {
		t.Run(cause.name, func(t *testing.T) {
			const callTimeout = 25 * time.Millisecond
			calls := &scriptedCaller{}
			calls.serve = func(ctx context.Context, subject string, msgType uint32, body []byte) ([]byte, error) {
				switch msgType {
				case msgids.TypeAuthLogin:
					return mustMarshal(t, &msgpb.LoginResp{Code: 0, PlayerId: 1, Token: "tk"}), nil
				case msgids.TypeRoutePick:
					if subject == "db.req.2" {
						if cause.timeout {
							return nil, awaitCallTimeout(ctx)
						}
						return nil, cause.err
					}
					if subject != "db.req.1" {
						return nil, fmt.Errorf("unexpected route.pick subject %s", subject)
					}
					return mustMarshal(t, &msgpb.RouteReply{Code: 0, Group: 1, GameInstance: 1, Epoch: 7}), nil
				case msgids.TypePlayerLogin:
					return mustMarshal(t, &msgpb.PlayerLoginResp{Code: 0, GateAddr: "10.0.0.1:11401",
						Group: 1, GameInstance: 1, Epoch: 7}), nil
				case msgids.TypeSessionActivate:
					return mustMarshal(t, &msgpb.SessionActivateResp{Code: 0, Message: "ok"}), nil
				default:
					return nil, fmt.Errorf("unexpected call %s type=%d", subject, msgType)
				}
			}
			log, buf := newBufferedLogger()
			m := &Module{log: log, calls: calls, timeout: callTimeout, dbDir: newStaticDBDirectory(1, 2, 3)}

			res, err := m.doLogin(context.Background(), "alice", "secret123")
			if err != nil {
				t.Fatalf("failover 后应登录成功: %v", err)
			}
			if res.GameInstance != 1 || res.Group != 1 || res.Epoch != 7 {
				t.Fatalf("登录结果错误: %+v", res)
			}
			got := calls.recorded()
			wantSubjects := []string{
				msgids.SubjectDbReq, "db.req.2", "db.req.1",
				msgids.PlayerLoginSubject(1, 1), msgids.SubjectDbReq,
			}
			wantTypes := []uint32{
				msgids.TypeAuthLogin, msgids.TypeRoutePick, msgids.TypeRoutePick,
				msgids.TypePlayerLogin, msgids.TypeSessionActivate,
			}
			if len(got) != len(wantTypes) {
				t.Fatalf("调用次数 = %d, want %d: %+v", len(got), len(wantTypes), got)
			}
			for i, c := range got {
				if c.subject != wantSubjects[i] || c.msgType != wantTypes[i] {
					t.Errorf("第 %d 次调用 = %s/%d, want %s/%d", i+1, c.subject, c.msgType,
						wantSubjects[i], wantTypes[i])
				}
				if c.ctxErr != nil {
					t.Errorf("第 %d 次调用进入时 ctx 已结束: %v", i+1, c.ctxErr)
				}
			}
			if strings.Contains(buf.String(), "回退到 db.req") {
				t.Errorf("目录可用时不应回退 db.req: %s", buf.String())
			}
		})
	}
}

// 回滚 route.del 同样按 owner 候选 failover：owner 无响应/超时后切到下一个 db 实例。
func TestRollbackRouteFailsOverToNextDbCandidate(t *testing.T) {
	causes := []struct {
		name    string
		timeout bool
		err     error
	}{
		{"no responders", false, natsclient.ErrNoResponders},
		{"timeout", true, nil},
	}
	for _, cause := range causes {
		t.Run(cause.name, func(t *testing.T) {
			const callTimeout = 20 * time.Millisecond
			calls := &scriptedCaller{}
			calls.serve = func(ctx context.Context, subject string, msgType uint32, body []byte) ([]byte, error) {
				if msgType != msgids.TypeRouteDel {
					return nil, fmt.Errorf("unexpected call %s type=%d", subject, msgType)
				}
				if subject == "db.req.2" {
					if cause.timeout {
						return nil, awaitCallTimeout(ctx)
					}
					return nil, cause.err
				}
				if subject != "db.req.1" {
					return nil, fmt.Errorf("unexpected route.del subject %s", subject)
				}
				return mustMarshal(t, &msgpb.RouteReply{Code: 0, Message: "ok"}), nil
			}
			log, buf := newBufferedLogger()
			m := &Module{log: log, calls: calls, timeout: callTimeout, dbDir: newStaticDBDirectory(1, 2, 3)}

			m.rollbackRoute(context.Background(), 1, 7)

			got := calls.recorded()
			if len(got) != 2 || got[0].subject != "db.req.2" || got[1].subject != "db.req.1" {
				t.Fatalf("回滚候选顺序错误: %+v", got)
			}
			for i, c := range got {
				if c.msgType != msgids.TypeRouteDel || c.ctxErr != nil || !c.hasDeadline {
					t.Errorf("第 %d 次回滚调用异常: %+v", i+1, c)
				}
			}
			if strings.Contains(buf.String(), "回滚路由失败") {
				t.Errorf("failover 成功后不应告警回滚失败: %s", buf.String())
			}
		})
	}
}

// 在途 route.pick 按开始时的快照依次尝试候选；请求处理期间发生的成员变更
// 只影响后续请求，不会改写本次已确定的候选序列。
func TestInFlightRoutePickUsesOldDbSnapshot(t *testing.T) {
	src := newFakeEtcdSource(
		etcdclient.ServiceKey("win_dev", "db", 1),
		etcdclient.ServiceKey("win_dev", "db", 2),
	)
	dir := newDBDirectory(testLogger(), "win_dev", src)
	if err := dir.start(context.Background()); err != nil {
		t.Fatalf("start: %v", err)
	}
	defer dir.stop()

	oldOrder := rankDbOwners(1, []int{1, 2})
	if len(oldOrder) != 2 {
		t.Fatalf("rankDbOwners = %v", oldOrder)
	}
	owner, next := oldOrder[0], oldOrder[1]
	ownerSubject := msgids.InstanceSubject("db", "req", owner)
	nextSubject := msgids.InstanceSubject("db", "req", next)
	const newID = 4

	calls := &scriptedCaller{}
	calls.serve = func(ctx context.Context, subject string, msgType uint32, body []byte) ([]byte, error) {
		if msgType != msgids.TypeRoutePick {
			return nil, fmt.Errorf("unexpected call %s type=%d", subject, msgType)
		}
		if subject == ownerSubject {
			// 在途请求处理中：next 下线、newID 上线。
			src.emit(
				etcdclient.Event{Type: "delete", Key: etcdclient.ServiceKey("win_dev", "db", next)},
				etcdclient.Event{Type: "put", Key: etcdclient.ServiceKey("win_dev", "db", newID)},
			)
			return nil, natsclient.ErrNoResponders
		}
		if subject == nextSubject {
			return mustMarshal(t, &msgpb.RouteReply{Code: 0, Group: 1, GameInstance: 1, Epoch: 7}), nil
		}
		return nil, fmt.Errorf("unexpected route.pick subject %s", subject)
	}
	m := &Module{log: testLogger(), calls: calls, timeout: time.Second, dbDir: dir}

	reply, err := m.pickRoute(context.Background(), 1, "alice", 0)
	if err != nil || reply.GetCode() != 0 || reply.GetGroup() != 1 {
		t.Fatalf("pickRoute = %+v, %v", reply, err)
	}
	got := calls.recorded()
	if len(got) != 2 || got[0].subject != ownerSubject || got[1].subject != nextSubject {
		t.Fatalf("在途请求应按旧快照继续尝试: %+v, want [%s %s]", got, ownerSubject, nextSubject)
	}

	newInstances := dir.instances()
	wantInstances := []int{owner, newID}
	sort.Ints(wantInstances)
	if !reflect.DeepEqual(newInstances, wantInstances) {
		t.Fatalf("目录快照 = %v, want %v", newInstances, wantInstances)
	}

	// 后续请求改用新快照：首选 owner 已按新实例集合重新计算，不会再选已下线的 next。
	calls.serve = func(ctx context.Context, subject string, msgType uint32, body []byte) ([]byte, error) {
		return mustMarshal(t, &msgpb.RouteReply{Code: 0, Group: 1, GameInstance: 2, Epoch: 8}), nil
	}
	if _, err := m.pickRoute(context.Background(), 1, "alice", 0); err != nil {
		t.Fatalf("第二次 pickRoute: %v", err)
	}
	got = calls.recorded()
	newOwnerSubject := msgids.InstanceSubject("db", "req", selectDbOwner(1, newInstances))
	if len(got) != 3 || got[2].subject != newOwnerSubject {
		t.Fatalf("新请求应使用新快照 owner %s，实际调用: %+v", newOwnerSubject, got)
	}
	if newOwnerSubject == nextSubject {
		t.Fatal("新快照不应再选到已下线的实例")
	}
}

// 端到端 HTTP：owner 定向可用时不应走 legacy 队列组（防止误回退）。
func TestHTTPLoginUsesDirectedDbOwner(t *testing.T) {
	calls := &scriptedCaller{}
	calls.serve = func(ctx context.Context, subject string, msgType uint32, body []byte) ([]byte, error) {
		switch msgType {
		case msgids.TypeAuthLogin:
			return mustMarshal(t, &msgpb.LoginResp{Code: 0, PlayerId: 1, Token: "tk"}), nil
		case msgids.TypeRoutePick:
			if subject != "db.req.2" {
				return nil, fmt.Errorf("route.pick 应定向到 owner db.req.2，实际 %s", subject)
			}
			return mustMarshal(t, &msgpb.RouteReply{Code: 0, Group: 1, GameInstance: 1, Epoch: 7}), nil
		case msgids.TypePlayerLogin:
			return mustMarshal(t, &msgpb.PlayerLoginResp{Code: 0, GateAddr: "10.0.0.1:11401",
				Group: 1, GameInstance: 1, Epoch: 7}), nil
		case msgids.TypeSessionActivate:
			if subject != msgids.SubjectDbReq {
				return nil, fmt.Errorf("session.activate 应留在 db.req，实际 %s", subject)
			}
			return mustMarshal(t, &msgpb.SessionActivateResp{Code: 0, Message: "ok"}), nil
		default:
			return nil, fmt.Errorf("unexpected call %s type=%d", subject, msgType)
		}
	}
	m := &Module{log: testLogger(), calls: calls, timeout: time.Second, dbDir: newStaticDBDirectory(1, 2, 3)}
	handler := newTestHandlerForModule(m)
	rec := httptest.NewRecorder()
	handler.ServeHTTP(rec, httptest.NewRequest(http.MethodPost, "/api/login",
		strings.NewReader(`{"username":"alice","password":"secret123"}`)))
	if rec.Code != http.StatusOK {
		t.Fatalf("status=%d body=%s", rec.Code, rec.Body.String())
	}
	got := calls.recorded()
	if len(got) != 4 {
		t.Fatalf("调用次数 = %d, want 4: %+v", len(got), got)
	}
	if got[0].subject != msgids.SubjectDbReq || got[1].subject != "db.req.2" ||
		got[3].subject != msgids.SubjectDbReq {
		t.Fatalf("subject 路由异常: %+v", got)
	}
	if got[1].ctxErr != nil || !got[1].hasDeadline {
		t.Fatalf("route.pick 调用 ctx 异常: %+v", got[1])
	}
}
