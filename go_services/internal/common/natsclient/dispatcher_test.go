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

func discardLogger() *slog.Logger {
	return slog.New(slog.NewTextHandler(io.Discard, nil))
}

func TestDispatcherRegisterValidation(t *testing.T) {
	d := NewDispatcher(discardLogger())
	h := func(context.Context, protocol.Meta, []byte) ([]byte, error) { return nil, nil }

	// 编号 0 与空 handler 都是非法登记
	if err := d.Register(0, h); !errors.Is(err, ErrInvalidMessageType) {
		t.Errorf("Register(0) err = %v, want ErrInvalidMessageType", err)
	}
	if err := d.Register(70001, nil); !errors.Is(err, ErrInvalidMessageType) {
		t.Errorf("Register(nil handler) err = %v, want ErrInvalidMessageType", err)
	}
	if len(d.Types()) != 0 {
		t.Errorf("Types() = %v, want empty", d.Types())
	}

	if err := d.Register(70001, h); err != nil {
		t.Fatalf("Register: %v", err)
	}
	if err := d.Register(60001, h); err != nil {
		t.Fatalf("Register: %v", err)
	}
	// 重复登记必须启动期报错
	if err := d.Register(70001, h); !errors.Is(err, ErrDuplicateMessageType) {
		t.Errorf("duplicate Register err = %v, want ErrDuplicateMessageType", err)
	}
	got := d.Types()
	if len(got) != 2 || got[0] != 60001 || got[1] != 70001 {
		t.Errorf("Types() = %v, want [60001 70001]", got)
	}
}

func TestDispatcherServeByType(t *testing.T) {
	d := NewDispatcher(discardLogger())
	var seenType uint32
	var seenBody []byte
	var seenMeta protocol.Meta

	if err := d.Register(70001, func(_ context.Context, meta protocol.Meta, body []byte) ([]byte, error) {
		seenType, seenBody, seenMeta = meta.Type, append([]byte(nil), body...), meta
		return []byte("chat-ok"), nil
	}); err != nil {
		t.Fatal(err)
	}
	if err := d.Register(60001, func(context.Context, protocol.Meta, []byte) ([]byte, error) {
		return []byte("mail-ok"), nil
	}); err != nil {
		t.Fatal(err)
	}

	body := []byte("payload")
	meta := protocol.Meta{Mode: protocol.ModeRequest, Type: 70001, UserUniqueID: 42, Sequence: 9}
	resp, err := d.Serve(context.Background(), meta, body)
	if err != nil {
		t.Fatalf("Serve: %v", err)
	}
	if string(resp) != "chat-ok" {
		t.Errorf("resp = %q, want chat-ok", resp)
	}
	if seenType != 70001 || string(seenBody) != "payload" {
		t.Errorf("handler got type=%d body=%q", seenType, seenBody)
	}
	if seenMeta.UserUniqueID != 42 || seenMeta.Sequence != 9 || seenMeta.Mode != protocol.ModeRequest {
		t.Errorf("handler meta = %+v", seenMeta)
	}

	resp, err = d.Serve(context.Background(), protocol.Meta{Mode: protocol.ModeMsg, Type: 60001}, nil)
	if err != nil || string(resp) != "mail-ok" {
		t.Errorf("Serve(60001) = %q, %v; want mail-ok", resp, err)
	}
}

func TestDispatcherUnknownTypeAndFallback(t *testing.T) {
	d := NewDispatcher(discardLogger())
	called := 0
	if err := d.Register(70001, func(context.Context, protocol.Meta, []byte) ([]byte, error) {
		called++
		return []byte("exact"), nil
	}); err != nil {
		t.Fatal(err)
	}

	_, err := d.Serve(context.Background(), protocol.Meta{Type: 79999}, nil)
	if !errors.Is(err, ErrUnknownMessageType) {
		t.Errorf("unknown type err = %v, want ErrUnknownMessageType", err)
	}
	if called != 0 {
		t.Errorf("exact handler called %d times, want 0", called)
	}

	fallback := 0
	d.SetFallback(func(context.Context, protocol.Meta, []byte) ([]byte, error) {
		fallback++
		return []byte("fallback"), nil
	})
	resp, err := d.Serve(context.Background(), protocol.Meta{Type: 79999}, nil)
	if err != nil || string(resp) != "fallback" || fallback != 1 {
		t.Errorf("fallback = %q, %v, calls=%d", resp, err, fallback)
	}
	// 精确编号优先于兜底
	resp, err = d.Serve(context.Background(), protocol.Meta{Type: 70001}, nil)
	if err != nil || string(resp) != "exact" || fallback != 1 || called != 1 {
		t.Errorf("exact = %q, %v, calls=%d fallback=%d", resp, err, called, fallback)
	}
}

func TestDispatcherResponseDoesNotDispatch(t *testing.T) {
	d := NewDispatcher(discardLogger())
	called := 0
	if err := d.Register(70001, func(context.Context, protocol.Meta, []byte) ([]byte, error) {
		called++
		return []byte("should-not-happen"), nil
	}); err != nil {
		t.Fatal(err)
	}
	d.SetFallback(func(context.Context, protocol.Meta, []byte) ([]byte, error) {
		called++
		return nil, nil
	})

	resp, err := d.Serve(context.Background(), protocol.Meta{
		Mode: protocol.ModeResponse, Type: 70001,
	}, nil)
	if err != nil || resp != nil || called != 0 {
		t.Errorf("Response: resp=%q err=%v called=%d", resp, err, called)
	}
}

func TestErrorCodeFor(t *testing.T) {
	if got := errorCodeFor(errors.New("boom")); got != 500 {
		t.Errorf("普通错误 code = %d, want 500", got)
	}
	if got := errorCodeFor(ErrUnknownMessageType); got != 400 {
		t.Errorf("未知类型 code = %d, want 400", got)
	}
	wrapped := errors.Join(errors.New("x"), ErrUnknownMessageType)
	if got := errorCodeFor(wrapped); got != 400 {
		t.Errorf("包装后的未知类型 code = %d, want 400", got)
	}
	if body := string(errorEnvelope(400, ErrUnknownMessageType)); !strings.Contains(body, `"code":400`) {
		t.Errorf("errorEnvelope = %s", body)
	}
}

func TestHandleDispatcherRejectsNil(t *testing.T) {
	c := &Client{}
	if _, err := c.HandleDispatcher("sub", "queue", nil); err == nil {
		t.Fatal("期望 nil dispatcher 返回错误")
	}
}

// TestIntegrationDispatcherWithNATS 用真实 NATS 验证「一个主题多个编号 +
// Request/Reply 往返」；未设置 SVC_TEST_NATS_URL 时跳过。
func TestIntegrationDispatcherWithNATS(t *testing.T) {
	url := os.Getenv("SVC_TEST_NATS_URL")
	if url == "" {
		t.Skip("未设置 SVC_TEST_NATS_URL，跳过 NATS 集成测试")
	}
	c, err := Connect(url, "dispatcher-test", discardLogger(), Options{RequestTimeout: 2 * time.Second, Cluster: "win_dev"})
	if err != nil {
		t.Fatalf("Connect: %v", err)
	}
	defer c.Close()

	runID := strconv.FormatInt(time.Now().UnixNano(), 10)
	subject := "dispatcher.test.cmd." + runID
	queue := "dispatcher-test-" + runID

	d := c.NewDispatcher()
	if err := d.Register(70001, func(_ context.Context, meta protocol.Meta, body []byte) ([]byte, error) {
		return append([]byte("chat:"), body...), nil
	}); err != nil {
		t.Fatal(err)
	}
	if err := d.Register(60001, func(_ context.Context, meta protocol.Meta, body []byte) ([]byte, error) {
		return append([]byte("mail:"), body...), nil
	}); err != nil {
		t.Fatal(err)
	}
	sub, err := c.HandleDispatcher(subject, queue, d)
	if err != nil {
		t.Fatalf("HandleDispatcher: %v", err)
	}
	defer func() { _ = sub.Unsubscribe() }()

	ctx, cancel := context.WithTimeout(context.Background(), 3*time.Second)
	defer cancel()
	for _, tc := range []struct {
		msgType uint32
		want    string
	}{
		{70001, "chat:ping"},
		{60001, "mail:ping"},
		{70001, "chat:ping"},
	} {
		meta, body, err := c.Call(ctx, subject, tc.msgType, []byte("ping"))
		if err != nil {
			t.Fatalf("Call type=%d: %v", tc.msgType, err)
		}
		if string(body) != tc.want {
			t.Errorf("Call type=%d body = %q, want %q", tc.msgType, body, tc.want)
		}
		if meta.Mode != protocol.ModeResponse || meta.Type != tc.msgType {
			t.Errorf("resp meta = %+v", meta)
		}
	}

	// 未登记编号：回 400 兜底错误体，且不阻塞后续消息
	_, body, err := c.Call(ctx, subject, 79999, []byte("x"))
	if err != nil {
		t.Fatalf("Call unknown type: %v", err)
	}
	if !strings.Contains(string(body), `"code":400`) {
		t.Errorf("unknown type body = %q", body)
	}
}
