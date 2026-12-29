package etcdclient

import (
	"context"
	"io"
	"log/slog"
	"os"
	"strings"
	"testing"
	"time"
)

type fakeMetrics struct {
	connected  float64
	failures   int
	operations map[string]int
}

func newFakeMetrics() *fakeMetrics {
	return &fakeMetrics{operations: map[string]int{}}
}
func (m *fakeMetrics) SetEtcdConnected(v float64) { m.connected = v }
func (m *fakeMetrics) IncEtcdConnectFailures()    { m.failures++ }
func (m *fakeMetrics) ObserveEtcdOperation(op, result string) {
	m.operations[op+"/"+result]++
}

func TestNormalizeEndpoints(t *testing.T) {
	cases := map[string][]string{
		"":                             nil,
		"127.0.0.1:2379":               {"127.0.0.1:2379"},
		" http://a:2379/ , b:2380 ,, ": {"http://a:2379", "b:2380"},
		"http://127.0.0.1:2379,http://10.0.0.2:2379": {"http://127.0.0.1:2379", "http://10.0.0.2:2379"},
	}
	for raw, want := range cases {
		got := NormalizeEndpoints(raw)
		if len(got) != len(want) {
			t.Errorf("NormalizeEndpoints(%q) = %v, want %v", raw, got, want)
			continue
		}
		for i := range want {
			if got[i] != want[i] {
				t.Errorf("NormalizeEndpoints(%q)[%d] = %q, want %q", raw, i, got[i], want[i])
			}
		}
	}
}

func TestServiceKey(t *testing.T) {
	if got := ServiceKey("win_dev", "mail", 2); got != "/win_dev/services/mail/2" {
		t.Errorf("ServiceKey = %q", got)
	}
}

func TestConnectWithoutEndpoints(t *testing.T) {
	m := newFakeMetrics()
	_, err := Connect(context.Background(), Options{Metrics: m, Log: slog.New(slog.NewTextHandler(io.Discard, nil))})
	if err == nil || !strings.Contains(err.Error(), "endpoints") {
		t.Fatalf("err = %v, want endpoints error", err)
	}
}

func TestConnectFailureRecordsMetrics(t *testing.T) {
	m := newFakeMetrics()
	_, err := Connect(context.Background(), Options{
		Endpoints:   []string{"127.0.0.1:1"}, // 必然连不上
		DialTimeout: 200 * time.Millisecond,
		Metrics:     m,
		Log:         slog.New(slog.NewTextHandler(io.Discard, nil)),
	})
	if err == nil {
		t.Fatal("连接不可达地址应失败")
	}
	if m.failures != 1 || m.connected != 0 {
		t.Errorf("指标异常: failures=%d connected=%v", m.failures, m.connected)
	}
}

func TestNilClientIsSafe(t *testing.T) {
	var c *Client
	if err := c.Ready(context.Background()); err != ErrNotConnected {
		t.Errorf("Ready = %v", err)
	}
	if _, _, err := c.Get(context.Background(), "k"); err != ErrNotConnected {
		t.Errorf("Get = %v", err)
	}
	if err := c.Put(context.Background(), "k", "v"); err != ErrNotConnected {
		t.Errorf("Put = %v", err)
	}
	if err := c.Delete(context.Background(), "k"); err != ErrNotConnected {
		t.Errorf("Delete = %v", err)
	}
	if _, err := c.GetPrefix(context.Background(), "k/"); err != ErrNotConnected {
		t.Errorf("GetPrefix = %v", err)
	}
	if _, err := c.Watch(context.Background(), "k", false, func([]Event) {}); err != ErrNotConnected {
		t.Errorf("Watch = %v", err)
	}
	if _, err := c.Register(context.Background(), "k", "v", 10); err != ErrNotConnected {
		t.Errorf("Register = %v", err)
	}
	if err := c.Close(); err != nil {
		t.Errorf("Close = %v", err)
	}
}

// TestIntegrationWithEtcd 是真实 etcd 往返测试；未设置 SVC_TEST_ETCD_URL 时跳过。
// 示例：SVC_TEST_ETCD_URL=127.0.0.1:2379 go test ./internal/common/etcdclient -run Integration -v
func TestIntegrationWithEtcd(t *testing.T) {
	raw := os.Getenv("SVC_TEST_ETCD_URL")
	if raw == "" {
		t.Skip("未设置 SVC_TEST_ETCD_URL，跳过 etcd 集成测试")
	}
	m := newFakeMetrics()
	c, err := Connect(context.Background(), Options{
		Endpoints:   NormalizeEndpoints(raw),
		DialTimeout: 2 * time.Second,
		Metrics:     m,
		Log:         slog.New(slog.NewTextHandler(io.Discard, nil)),
		Cluster:     "win_dev",
	})
	if err != nil {
		t.Fatalf("Connect: %v", err)
	}
	defer c.Close()

	key := "/win_dev/test/etcdclient/hello"
	if err := c.Put(context.Background(), key, "world"); err != nil {
		t.Fatalf("Put: %v", err)
	}
	value, found, err := c.Get(context.Background(), key)
	if err != nil || !found || value != "world" {
		t.Fatalf("Get = %q, %v, %v", value, found, err)
	}
	stop, err := c.Register(context.Background(), ServiceKey("win_dev", "mail", 99), "127.0.0.1:18600", 10)
	if err != nil {
		t.Fatalf("Register: %v", err)
	}
	if _, found, _ := c.Get(context.Background(), ServiceKey("win_dev", "mail", 99)); !found {
		t.Error("服务注册键不存在")
	}
	stop()
	if err := c.Delete(context.Background(), key); err != nil {
		t.Fatalf("Delete: %v", err)
	}
	if m.operations["put/ok"] == 0 || m.connected != 1 {
		t.Errorf("指标异常: %+v connected=%v", m.operations, m.connected)
	}
}
