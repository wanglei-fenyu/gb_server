package robot_test

import (
	"context"
	"encoding/json"
	"hash/fnv"
	"io"
	"log/slog"
	"net"
	"net/http"
	"os"
	"path/filepath"
	"reflect"
	"strings"
	"sync"
	"testing"
	"time"

	"gbserver/go_services/internal/common/msgids"
	"gbserver/go_services/internal/common/protocol"
	"gbserver/go_services/internal/common/tcpframe"
	"gbserver/go_services/internal/modules/robot"
	_ "gbserver/go_services/internal/modules/robot/cases"
	msgpb "gbserver/go_services/protobuf"
	"google.golang.org/protobuf/proto"
)

type fakeBackend struct {
	mu            sync.Mutex
	loginCode     int
	registers     int
	logins        int
	registerTimes []time.Time
	seen          map[string]bool
}

func newFakeBackend() *fakeBackend {
	return &fakeBackend{loginCode: http.StatusOK, seen: make(map[string]bool)}
}

func (f *fakeBackend) Do(req *http.Request) (*http.Response, error) {
	var cred map[string]string
	if err := json.NewDecoder(req.Body).Decode(&cred); err != nil {
		return nil, err
	}
	f.mu.Lock()
	defer f.mu.Unlock()
	f.seen[cred["username"]] = true
	switch req.URL.Path {
	case "/api/register":
		f.registers++
		f.registerTimes = append(f.registerTimes, time.Now())
		return httpReply(http.StatusOK, `{"code":0,"msg":"ok","data":{"player_id":1}}`), nil
	case "/api/login":
		f.logins++
		if f.loginCode != http.StatusOK {
			return httpReply(f.loginCode, `{"code":401,"msg":"invalid credentials"}`), nil
		}
		h := fnv.New64a()
		_, _ = h.Write([]byte(cred["username"]))
		pid := h.Sum64()%100000 + 1
		body, _ := json.Marshal(map[string]any{
			"code": 0, "msg": "ok",
			"data": map[string]any{
				"player_id": pid, "token": "tk", "gateway": "127.0.0.1:11401",
				"group": 1, "game_instance": 1, "epoch": 7, "expires_in": 86400,
			},
		})
		return httpReply(http.StatusOK, string(body)), nil
	default:
		return httpReply(http.StatusNotFound, `{}`), nil
	}
}

func httpReply(status int, body string) *http.Response {
	return &http.Response{
		StatusCode: status, Body: io.NopCloser(strings.NewReader(body)),
		Header: make(http.Header),
	}
}

func fakeDial(_, _ string, _ time.Duration) (net.Conn, error) {
	client, server := net.Pipe()
	go func() {
		defer server.Close()
		for {
			meta, body, err := tcpframe.ReadFrame(server)
			if err != nil {
				return
			}
			var out []byte
			var replyType uint32
			switch meta.Type {
			case msgids.TypeHeartbeatPing:
				var ping msgpb.Ping
				if err := proto.Unmarshal(body, &ping); err != nil {
					return
				}
				out, _ = proto.Marshal(&msgpb.Pong{TimestampMs: ping.GetTimestampMs()})
				replyType = msgids.TypeHeartbeatPong
			case msgids.TypeGameClientMsg:
				var cm msgpb.ClientMessage
				if err := proto.Unmarshal(body, &cm); err != nil {
					return
				}
				out, _ = proto.Marshal(&msgpb.EchoMessage{
					PlayerId: cm.GetPlayerId(), Payload: cm.GetPayload(), Sequence: cm.GetSequence(),
				})
				replyType = msgids.TypeGameClientEcho
			default:
				return
			}
			if err := tcpframe.WriteFrame(server, protocol.Meta{
				Mode: protocol.ModeMsg, UserUniqueID: meta.UserUniqueID,
				Type: replyType, Sequence: meta.Sequence,
			}, out); err != nil {
				return
			}
		}
	}()
	return client, nil
}

func testLogger() *slog.Logger {
	return slog.New(slog.NewTextHandler(io.Discard, nil))
}

func caseIDs(plan *robot.Plan) []int {
	out := make([]int, 0, len(plan.Cases))
	for _, c := range plan.Cases {
		out = append(out, c.ID())
	}
	return out
}

func TestBuildPlanScenariosAndRequires(t *testing.T) {
	cfg := robot.DefaultConfig()
	cfg.Scenarios = map[string][]robot.CaseRef{
		"gate": {{ID: 4, Raw: "4"}, {ID: 5, Raw: "5"}},
	}
	refs, err := robot.ParseCaseRefs("@gate")
	if err != nil {
		t.Fatal(err)
	}
	cfg.Run.Cases = refs
	plan, err := robot.BuildPlan(cfg, robot.DefaultRegistry)
	if err != nil {
		t.Fatal(err)
	}
	want := []int{1, 2, 3, 4, 5}
	if got := caseIDs(plan); !reflect.DeepEqual(got, want) {
		t.Fatalf("依赖补齐后用例序列 = %v，期望 %v", got, want)
	}
	cfg.Run.Cases = []robot.CaseRef{{ID: 5, Raw: "5"}}
	plan, err = robot.BuildPlan(cfg, robot.DefaultRegistry)
	if err != nil {
		t.Fatal(err)
	}
	if got := caseIDs(plan); !reflect.DeepEqual(got, []int{1, 2, 3, 5}) {
		t.Fatalf("单用例依赖补齐 = %v", got)
	}
}

type fakeCase struct {
	id, req int
}

func (f fakeCase) ID() int                                                 { return f.id }
func (f fakeCase) Name() string                                            { return "fake" }
func (f fakeCase) Requires() []int                                         { return []int{f.req} }
func (fakeCase) Run(context.Context, *robot.Session, map[string]any) error { return nil }

func TestBuildPlanValidation(t *testing.T) {
	cfg := robot.DefaultConfig()
	cfg.Run.Cases = []robot.CaseRef{{ID: 999, Raw: "999"}}
	if _, err := robot.BuildPlan(cfg, robot.DefaultRegistry); err == nil {
		t.Fatal("未知用例编号应报错")
	}
	cfg.Run.Cases = []robot.CaseRef{{Scenario: "missing", Raw: "@missing"}}
	if _, err := robot.BuildPlan(cfg, robot.DefaultRegistry); err == nil {
		t.Fatal("未知场景应报错")
	}
	cfg.Run.Cases = []robot.CaseRef{{ID: 1, Raw: "1"}}
	cfg.CasesParams = map[int]map[string]any{777: {"x": 1}}
	if _, err := robot.BuildPlan(cfg, robot.DefaultRegistry); err == nil {
		t.Fatal("cases_params 未知编号应报错")
	}
	reg := robot.NewRegistry()
	_ = reg.Register(fakeCase{id: 10, req: 11})
	_ = reg.Register(fakeCase{id: 11, req: 10})
	cfg.CasesParams = nil
	cfg.Run.Cases = []robot.CaseRef{{ID: 10, Raw: "10"}}
	if _, err := robot.BuildPlan(cfg, reg); err == nil {
		t.Fatal("requires 存在环应报错")
	}
	if err := reg.Register(fakeCase{id: 10, req: 0}); err == nil {
		t.Fatal("重复编号应报错")
	}
}

func TestExpandAccountsModesAndShard(t *testing.T) {
	cfg := robot.DefaultConfig()
	cfg.Accounts = robot.AccountConfig{
		Mode: "range", Prefix: "u_", Start: 1, End: 10, Pad: 3, Password: "pwd",
	}
	cfg.Load.Concurrency = 2
	cfg.Load.ShardIndex = 1
	cfg.Load.ShardTotal = 2
	plan, err := robot.BuildPlan(cfg, robot.DefaultRegistry)
	if err != nil {
		t.Fatal(err)
	}
	if len(plan.Accounts) != 5 || plan.Accounts[0].Username != "u_002" || plan.Accounts[0].Password != "pwd" {
		t.Fatalf("分片账号异常: %+v", plan.Accounts)
	}

	dir := t.TempDir()
	file := filepath.Join(dir, "accounts.csv")
	if err := os.WriteFile(file, []byte("# comment\nalice,secret\nbob\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	cfg.Accounts = robot.AccountConfig{Mode: "file", File: file, Password: "default"}
	cfg.Load.ShardIndex, cfg.Load.ShardTotal = 0, 1
	plan, err = robot.BuildPlan(cfg, robot.DefaultRegistry)
	if err != nil {
		t.Fatal(err)
	}
	if len(plan.Accounts) != 2 || plan.Accounts[0] != (robot.Account{"alice", "secret"}) ||
		plan.Accounts[1] != (robot.Account{"bob", "default"}) {
		t.Fatalf("文件账号异常: %+v", plan.Accounts)
	}

	cfg.Accounts = robot.AccountConfig{Mode: "random", Prefix: "r_", Count: 3, Password: "p"}
	plan, err = robot.BuildPlan(cfg, robot.DefaultRegistry)
	if err != nil || len(plan.Accounts) != 3 || !strings.HasPrefix(plan.Accounts[0].Username, "r_") {
		t.Fatalf("随机账号异常: %+v %v", plan, err)
	}
}

func TestRunSuiteMultiVU(t *testing.T) {
	cfg := robot.DefaultConfig()
	cfg.Run.Cases = []robot.CaseRef{{ID: 1, Raw: "1"}, {ID: 2, Raw: "2"}, {ID: 3, Raw: "3"},
		{ID: 4, Raw: "4"}, {ID: 5, Raw: "5"}, {ID: 6, Raw: "6"}}
	cfg.Accounts = robot.AccountConfig{Mode: "fixed", List: []string{"alice", "bob"}, Password: "secret"}
	cfg.Load.Concurrency = 2
	cfg.Load.Iterations = 2
	cfg.CasesParams = map[int]map[string]any{5: {"messages": 2, "trace": false}}
	cfg.Report.Format = []string{"console", "json"}
	cfg.Report.Output = filepath.Join(t.TempDir(), "report.json")
	cfg.Report.Interval = 0

	backend := newFakeBackend()
	rep, err := robot.RunSuite(context.Background(), cfg, robot.DefaultRegistry, robot.RunOptions{
		LoginBaseURL: "http://login", HTTPDo: backend.Do, Dial: fakeDial, Log: testLogger(),
	})
	if err != nil {
		t.Fatal(err)
	}
	if rep.TotalExecutions != 24 || rep.TotalFail != 0 {
		t.Fatalf("统计异常: exec=%d fail=%d", rep.TotalExecutions, rep.TotalFail)
	}
	for _, c := range rep.Cases {
		if c.Count != 4 || c.Success != 4 {
			t.Fatalf("用例 %d 计数异常: %+v", c.ID, c)
		}
	}
	if backend.registers != 4 || backend.logins != 4 || len(backend.seen) != 2 {
		t.Fatalf("后端调用异常: registers=%d logins=%d seen=%v", backend.registers, backend.logins, backend.seen)
	}
	data, err := os.ReadFile(cfg.Report.Output)
	if err != nil || !strings.Contains(string(data), `"total_success": 24`) {
		t.Fatalf("JSON 报告异常: %v %s", err, data)
	}
}

func TestRunSuiteRampUpLaunchesWithinWindow(t *testing.T) {
	cfg := robot.DefaultConfig()
	cfg.Run.Cases = []robot.CaseRef{{ID: 1, Raw: "1"}}
	cfg.Accounts = robot.AccountConfig{Mode: "range", Prefix: "u_", Start: 1, End: 10, Pad: 3, Password: "pwd"}
	cfg.KeepAlive.Enabled = false
	cfg.Load.Concurrency = 10
	cfg.Load.Iterations = 1
	cfg.Load.RampUp = 100 * time.Millisecond
	cfg.Report.Format = []string{"console"}
	cfg.Report.Interval = 0

	backend := newFakeBackend()
	rep, err := robot.RunSuite(context.Background(), cfg, robot.DefaultRegistry, robot.RunOptions{
		LoginBaseURL: "http://login", HTTPDo: backend.Do, Dial: fakeDial, Log: testLogger(),
	})
	if err != nil {
		t.Fatal(err)
	}
	if rep.TotalExecutions != 10 || rep.TotalFail != 0 {
		t.Fatalf("统计异常: exec=%d fail=%d", rep.TotalExecutions, rep.TotalFail)
	}
	backend.mu.Lock()
	times := append([]time.Time(nil), backend.registerTimes...)
	backend.mu.Unlock()
	if len(times) != 10 {
		t.Fatalf("注册次数异常: %d", len(times))
	}
	spread := times[len(times)-1].Sub(times[0])
	// 爬坡 100ms 应均匀铺开在 ~100ms 内；旧实现按 i 累加 sleep 会拖到 ~450ms。
	if spread > 250*time.Millisecond {
		t.Fatalf("爬坡耗时过长: %v（应约 100ms）", spread)
	}
}

type keepAliveDialer struct {
	mu         sync.Mutex
	opens      int
	closes     int
	pings      int
	dropAtPing int
	seenSeq    map[uint64]bool
	dupSeq     bool
}

type countingConn struct {
	net.Conn
	once    sync.Once
	onClose func()
}

func (c *countingConn) Close() error {
	err := c.Conn.Close()
	c.once.Do(c.onClose)
	return err
}

func (d *keepAliveDialer) Dial(_, _ string, _ time.Duration) (net.Conn, error) {
	client, server := net.Pipe()
	d.mu.Lock()
	d.opens++
	d.mu.Unlock()
	go func() {
		defer server.Close()
		for {
			meta, body, err := tcpframe.ReadFrame(server)
			if err != nil {
				return
			}
			var out []byte
			var replyType uint32
			switch meta.Type {
			case msgids.TypeHeartbeatPing:
				var ping msgpb.Ping
				if err := proto.Unmarshal(body, &ping); err != nil {
					return
				}
				out, _ = proto.Marshal(&msgpb.Pong{TimestampMs: ping.GetTimestampMs()})
				replyType = msgids.TypeHeartbeatPong
				d.mu.Lock()
				d.pings++
				drop := d.dropAtPing > 0 && d.pings == d.dropAtPing
				d.mu.Unlock()
				if drop {
					return
				}
			case msgids.TypeGameClientMsg:
				var cm msgpb.ClientMessage
				if err := proto.Unmarshal(body, &cm); err != nil {
					return
				}
				d.mu.Lock()
				if d.seenSeq == nil {
					d.seenSeq = make(map[uint64]bool)
				}
				if d.seenSeq[cm.GetSequence()] {
					d.dupSeq = true
				}
				d.seenSeq[cm.GetSequence()] = true
				d.mu.Unlock()
				out, _ = proto.Marshal(&msgpb.EchoMessage{
					PlayerId: cm.GetPlayerId(), Payload: cm.GetPayload(), Sequence: cm.GetSequence(),
				})
				replyType = msgids.TypeGameClientEcho
			default:
				return
			}
			if err := tcpframe.WriteFrame(server, protocol.Meta{
				Mode: protocol.ModeMsg, UserUniqueID: meta.UserUniqueID,
				Type: replyType, Sequence: meta.Sequence,
			}, out); err != nil {
				return
			}
		}
	}()
	return &countingConn{Conn: client, onClose: func() {
		d.mu.Lock()
		d.closes++
		d.mu.Unlock()
	}}, nil
}

func TestKeepAliveConfigValidation(t *testing.T) {
	cfg := robot.DefaultConfig()
	cfg.KeepAlive.Enabled = true
	if _, err := robot.BuildPlan(cfg, robot.DefaultRegistry); err != nil {
		t.Fatalf("常驻模式允许 duration=0 且 iterations=0: %v", err)
	}
	cfg.KeepAlive.PingInterval = 21 * time.Second
	if _, err := robot.BuildPlan(cfg, robot.DefaultRegistry); err == nil {
		t.Fatal("心跳间隔超过 20s 应报错")
	}
	cfg.KeepAlive.PingInterval = 5 * time.Second
	cfg.Run.Cases = []robot.CaseRef{{ID: 6, Raw: "6"}}
	if _, err := robot.BuildPlan(cfg, robot.DefaultRegistry); err == nil {
		t.Fatal("常驻模式包含 disconnect 应报错")
	}
	cfg.Run.Cases = []robot.CaseRef{{ID: 1, Raw: "1"}, {ID: 2, Raw: "2"}, {ID: 3, Raw: "3"}}
	cfg.KeepAlive.EchoInterval = time.Second
	plan, err := robot.BuildPlan(cfg, robot.DefaultRegistry)
	if err != nil {
		t.Fatal(err)
	}
	if got := caseIDs(plan); !reflect.DeepEqual(got, []int{1, 2, 3, 4, 5}) {
		t.Fatalf("常驻模式应自动补齐 heartbeat/echo: %v", got)
	}
	cfg.KeepAlive.Enabled = false
	cfg.Load.Duration, cfg.Load.Iterations = 0, 0
	if _, err := robot.BuildPlan(cfg, robot.DefaultRegistry); err == nil {
		t.Fatal("非保活模式 duration 与 iterations 都为 0 应报错")
	}
}

func TestRunSuiteKeepAlive(t *testing.T) {
	cfg := robot.DefaultConfig()
	cfg.Run.Cases = []robot.CaseRef{{ID: 1, Raw: "1"}, {ID: 2, Raw: "2"}, {ID: 3, Raw: "3"}}
	cfg.KeepAlive = robot.KeepAliveConfig{
		Enabled: true, PingInterval: 20 * time.Millisecond, EchoInterval: 40 * time.Millisecond,
		Reconnect: true, ReconnectDelay: 10 * time.Millisecond,
	}
	cfg.Load.Duration = 160 * time.Millisecond
	cfg.Report.Interval = 0

	backend := newFakeBackend()
	dialer := &keepAliveDialer{}
	rep, err := robot.RunSuite(context.Background(), cfg, robot.DefaultRegistry, robot.RunOptions{
		LoginBaseURL: "http://login", HTTPDo: backend.Do, Dial: dialer.Dial, Log: testLogger(),
	})
	if err != nil {
		t.Fatal(err)
	}
	if rep.TotalFail != 0 {
		t.Fatalf("保活期间不应有失败: %+v", rep)
	}
	if backend.registers != 1 || backend.logins != 1 || dialer.opens != 1 {
		t.Fatalf("保活期间不应重新注册/登录/重连: registers=%d logins=%d opens=%d",
			backend.registers, backend.logins, dialer.opens)
	}
	dialer.mu.Lock()
	pings := dialer.pings
	dialer.mu.Unlock()
	if pings < 3 {
		t.Fatalf("保活心跳次数过少: %d", pings)
	}
	byID := map[int]robot.CaseStat{}
	for _, c := range rep.Cases {
		byID[c.ID] = c
	}
	if byID[4].Success < 3 || byID[5].Success < 1 {
		t.Fatalf("心跳/echo 统计异常: %+v", rep.Cases)
	}
}

func TestRunSuiteKeepAliveDistinctSequences(t *testing.T) {
	cfg := robot.DefaultConfig()
	cfg.Run.Cases = []robot.CaseRef{{ID: 1, Raw: "1"}, {ID: 2, Raw: "2"}, {ID: 3, Raw: "3"}}
	cfg.Accounts = robot.AccountConfig{Mode: "fixed", List: []string{"alice", "bob"}, Password: "secret"}
	cfg.Load.Concurrency = 2
	cfg.KeepAlive = robot.KeepAliveConfig{
		Enabled: true, PingInterval: 50 * time.Millisecond, EchoInterval: 30 * time.Millisecond,
		Reconnect: true, ReconnectDelay: 10 * time.Millisecond,
	}
	cfg.Load.Duration = 160 * time.Millisecond
	cfg.Report.Interval = 0

	backend := newFakeBackend()
	dialer := &keepAliveDialer{}
	rep, err := robot.RunSuite(context.Background(), cfg, robot.DefaultRegistry, robot.RunOptions{
		LoginBaseURL: "http://login", HTTPDo: backend.Do, Dial: dialer.Dial, Log: testLogger(),
	})
	if err != nil {
		t.Fatal(err)
	}
	dialer.mu.Lock()
	dup, count := dialer.dupSeq, len(dialer.seenSeq)
	dialer.mu.Unlock()
	if dup {
		t.Fatal("多个 VU 的 echo sequence 出现重复，会导致服务端 pending 串包")
	}
	if count < 4 || rep.TotalFail != 0 {
		t.Fatalf("保活 echo 异常: seq_count=%d fail=%d", count, rep.TotalFail)
	}
}

func TestRunSuiteKeepAliveEchoMessagesConcurrent(t *testing.T) {
	cfg := robot.DefaultConfig()
	cfg.Run.Cases = []robot.CaseRef{{ID: 1, Raw: "1"}, {ID: 2, Raw: "2"}, {ID: 3, Raw: "3"}}
	cfg.Accounts = robot.AccountConfig{
		Mode: "fixed", List: []string{"a", "b", "c", "d", "e", "f", "g", "h"}, Password: "secret",
	}
	cfg.Load.Concurrency = 8
	cfg.CasesParams = map[int]map[string]any{5: {"messages": 2, "trace": true}}
	cfg.KeepAlive = robot.KeepAliveConfig{
		Enabled: true, PingInterval: 20 * time.Millisecond, EchoInterval: 20 * time.Millisecond,
		EchoMessages: 2, Reconnect: true, ReconnectDelay: 10 * time.Millisecond,
	}
	cfg.Load.Duration = 200 * time.Millisecond
	cfg.Report.Interval = 0

	backend := newFakeBackend()
	dialer := &keepAliveDialer{}
	rep, err := robot.RunSuite(context.Background(), cfg, robot.DefaultRegistry, robot.RunOptions{
		LoginBaseURL: "http://login", HTTPDo: backend.Do, Dial: dialer.Dial, Log: testLogger(),
	})
	if err != nil {
		t.Fatal(err)
	}
	if rep.TotalFail != 0 {
		t.Fatalf("并发保活 echo 不应失败: %+v", rep)
	}
}

func TestRunSuiteKeepAliveReconnect(t *testing.T) {
	cfg := robot.DefaultConfig()
	cfg.Run.Cases = []robot.CaseRef{{ID: 1, Raw: "1"}, {ID: 2, Raw: "2"}, {ID: 3, Raw: "3"}}
	cfg.KeepAlive = robot.KeepAliveConfig{
		Enabled: true, PingInterval: 20 * time.Millisecond,
		Reconnect: true, ReconnectDelay: 10 * time.Millisecond,
	}
	cfg.Load.Duration = 180 * time.Millisecond
	cfg.Report.Interval = 0

	backend := newFakeBackend()
	dialer := &keepAliveDialer{dropAtPing: 1}
	rep, err := robot.RunSuite(context.Background(), cfg, robot.DefaultRegistry, robot.RunOptions{
		LoginBaseURL: "http://login", HTTPDo: backend.Do, Dial: dialer.Dial, Log: testLogger(),
	})
	if err != nil {
		t.Fatal(err)
	}
	if backend.logins < 2 || dialer.opens < 2 {
		t.Fatalf("断线后应自动重连: logins=%d opens=%d", backend.logins, dialer.opens)
	}
	for _, c := range rep.Cases {
		if c.ID == 4 && c.Success < 2 {
			t.Fatalf("重连后心跳应恢复: %+v", c)
		}
	}
}

func TestRunSuiteFailFastAndClassification(t *testing.T) {
	cfg := robot.DefaultConfig()
	cfg.Run.Cases = []robot.CaseRef{{ID: 1, Raw: "1"}, {ID: 2, Raw: "2"}, {ID: 3, Raw: "3"}}
	cfg.OnError.Policy = "fail_fast"
	cfg.Report.Format = []string{"console"}
	cfg.Report.Interval = 0

	backend := newFakeBackend()
	backend.loginCode = http.StatusUnauthorized
	rep, err := robot.RunSuite(context.Background(), cfg, robot.DefaultRegistry, robot.RunOptions{
		LoginBaseURL: "http://login", HTTPDo: backend.Do, Dial: fakeDial, Log: testLogger(),
	})
	if err != nil {
		t.Fatal(err)
	}
	if rep.TotalFail != 1 || rep.StoppedBy != "fail_fast" {
		t.Fatalf("失败熔断异常: %+v", rep)
	}
	if rep.Cases[1].Errors[robot.ErrKindServer] != 1 {
		t.Fatalf("错误分类异常: %+v", rep.Cases[1].Errors)
	}
}
