package natsclient

import (
	"context"
	"errors"
	"io"
	"log/slog"
	"os"
	"strconv"
	"strings"
	"testing"
	"time"

	"gbserver/go_services/internal/common/protocol"
)

// TestIntegrationWithNATS 是真实 NATS 往返测试；未设置 SVC_TEST_NATS_URL 时跳过。
// 示例：
//
//	SVC_TEST_NATS_URL=nats://127.0.0.1:4222 go test ./internal/natsclient -run Integration -v
func TestIntegrationWithNATS(t *testing.T) {
	url := os.Getenv("SVC_TEST_NATS_URL")
	if url == "" {
		t.Skip("未设置 SVC_TEST_NATS_URL，跳过 NATS 集成测试")
	}
	log := slog.New(slog.NewTextHandler(io.Discard, nil))
	c, err := Connect(url, "template-test", log, Options{RequestTimeout: 2 * time.Second, Cluster: "win_dev"})
	if err != nil {
		t.Fatalf("Connect: %v", err)
	}
	defer c.Close()

	runID := strconv.FormatInt(time.Now().UnixNano(), 10)
	cmdSubject := "template.test.cmd." + runID
	evtSubject := "template.test.evt." + runID
	queue := "template-test-" + runID

	// 同步命令：验证 Meta 头往返与服务端解包。
	sub, err := c.Handle(cmdSubject, queue, func(_ context.Context, meta protocol.Meta, body []byte) ([]byte, error) {
		if meta.Mode != protocol.ModeRequest {
			t.Errorf("handler meta.Mode = %d, want Request", meta.Mode)
		}
		if meta.Type != 7 {
			t.Errorf("handler meta.Type = %d, want 7", meta.Type)
		}
		return append([]byte("echo:"), body...), nil
	})
	if err != nil {
		t.Fatalf("Handle: %v", err)
	}
	defer func() { _ = sub.Unsubscribe() }()

	ctx, cancel := context.WithTimeout(context.Background(), 3*time.Second)
	defer cancel()
	meta, body, err := c.Call(ctx, cmdSubject, 7, []byte("ping"))
	if err != nil {
		t.Fatalf("Call: %v", err)
	}
	if string(body) != "echo:ping" {
		t.Errorf("resp body = %q, want echo:ping", body)
	}
	if meta.Mode != protocol.ModeResponse {
		t.Errorf("resp meta.Mode = %d, want Response", meta.Mode)
	}

	// handler 返回错误：应收到 500 兜底 JSON 错误体，且不阻塞后续消息。
	errSubject := "template.test.err." + runID
	errSub, err := c.Handle(errSubject, queue, func(context.Context, protocol.Meta, []byte) ([]byte, error) {
		return nil, errors.New("业务失败")
	})
	if err != nil {
		t.Fatalf("Handle err handler: %v", err)
	}
	defer func() { _ = errSub.Unsubscribe() }()
	_, body, err = c.Call(ctx, errSubject, 0, []byte("x"))
	if err != nil {
		t.Fatalf("Call err subject: %v", err)
	}
	if !strings.Contains(string(body), `"code":500`) {
		t.Errorf("error body = %q", body)
	}

	// 异步事件：发布后应触发订阅回调，meta.Mode 为 Msg。
	gotEvt := make(chan protocol.Meta, 1)
	evtSub, err := c.Handle(evtSubject, "", func(_ context.Context, meta protocol.Meta, _ []byte) ([]byte, error) {
		gotEvt <- meta
		return nil, nil
	})
	if err != nil {
		t.Fatalf("Handle event: %v", err)
	}
	defer func() { _ = evtSub.Unsubscribe() }()
	if err := c.PublishEvent(evtSubject, 9, []byte("evt")); err != nil {
		t.Fatalf("PublishEvent: %v", err)
	}
	select {
	case m := <-gotEvt:
		if m.Mode != protocol.ModeMsg || m.Type != 9 {
			t.Errorf("event meta = %+v", m)
		}
	case <-time.After(2 * time.Second):
		t.Fatal("未收到异步事件")
	}

	// 无订阅者：应返回 ErrNoResponders。
	if _, _, err := c.Call(ctx, "template.test.nobody."+runID, 0, []byte("x")); !errors.Is(err, ErrNoResponders) {
		t.Errorf("no-responders err = %v, want ErrNoResponders", err)
	}
}

// TestConnectFailsFast 验证不可达地址会快速返回错误，而不是挂起。
func TestConnectFailsFast(t *testing.T) {
	log := slog.New(slog.NewTextHandler(io.Discard, nil))
	start := time.Now()
	c, err := Connect("nats://127.0.0.1:1", "template-test", log, Options{})
	if err == nil {
		c.Close()
		t.Fatal("期望连接失败")
	}
	if elapsed := time.Since(start); elapsed > 3*time.Second {
		t.Errorf("连接失败耗时 %s，期望快速失败", elapsed)
	}
	if !strings.Contains(err.Error(), "NATS") {
		t.Errorf("err = %v, want wrapped NATS error", err)
	}
}

// TestWireSubjectAndQueue 验证逻辑 subject/队列组到集群前缀 wire 形态的转换规则。
func TestWireSubjectAndQueue(t *testing.T) {
	c := &Client{cluster: "win_dev"}
	cases := []struct{ in, want string }{
		{"db.req", "win_dev.db.req"},
		{"game.1.2.player.login", "win_dev.game.1.2.player.login"},
		{"_INBOX.abc", "_INBOX.abc"},
		{"", ""},
	}
	for _, tc := range cases {
		if got := c.wireSubject(tc.in); got != tc.want {
			t.Errorf("wireSubject(%q) = %q, want %q", tc.in, got, tc.want)
		}
	}
	if got := c.wireQueue("db-svc"); got != "win_dev-db-svc" {
		t.Errorf("wireQueue = %q", got)
	}
	if got := c.wireQueue(""); got != "" {
		t.Errorf("wireQueue empty = %q", got)
	}
	noCluster := &Client{}
	if got := noCluster.wireSubject("db.req"); got != "db.req" {
		t.Errorf("no cluster wireSubject = %q", got)
	}
	if got := noCluster.wireQueue("db-svc"); got != "db-svc" {
		t.Errorf("no cluster wireQueue = %q", got)
	}
}
