package etcdclient

import (
	"context"
	"os"
	"reflect"
	"strings"
	"testing"
	"time"
)

func TestRegistryKeys(t *testing.T) {
	if got := ServiceKeyPrefix("win_dev"); got != "/win_dev/services/" {
		t.Errorf("ServiceKeyPrefix = %q", got)
	}
	if got := GroupKeyPrefix("win_dev"); got != "/win_dev/groups/" {
		t.Errorf("GroupKeyPrefix = %q", got)
	}
	if got := ServiceKey("win_dev", "mail", 2); got != "/win_dev/services/mail/2" {
		t.Errorf("ServiceKey = %q", got)
	}
	if got := ServicePrefix("win_dev", "db"); got != "/win_dev/services/db/" {
		t.Errorf("ServicePrefix = %q", got)
	}
	if got := GroupKey("win_dev", 1, "game", 2); got != "/win_dev/groups/1/game/2" {
		t.Errorf("GroupKey = %q", got)
	}
	if got := GroupKey("win_dev", 3, "gateway", 1); got != "/win_dev/groups/3/gateway/1" {
		t.Errorf("GroupKey = %q", got)
	}
}

func TestInstanceKeys(t *testing.T) {
	grouped := ServiceInstance{Service: "game", AppType: 2, Instance: 2, Group: 1}
	want := []string{"/win_dev/services/game/2", "/win_dev/groups/1/game/2"}
	if got := InstanceKeys("win_dev", grouped); !reflect.DeepEqual(got, want) {
		t.Errorf("InstanceKeys = %v, want %v", got, want)
	}

	ungrouped := grouped
	ungrouped.Group = -1
	want = []string{"/win_dev/services/game/2"}
	if got := InstanceKeys("win_dev", ungrouped); !reflect.DeepEqual(got, want) {
		t.Errorf("未分组应只写主键，得到 %v", got)
	}
}

// 未配置集群名时 RegisterInstance 必须拒绝（避免不同平台写到同一 etcd 命名空间）。
func TestRegisterInstanceRequiresCluster(t *testing.T) {
	c := &Client{cluster: ""}
	_, err := c.RegisterInstance(context.Background(),
		ServiceInstance{Service: "login", AppType: 5, Instance: 1}, 10)
	if err == nil || !strings.Contains(err.Error(), "集群名") {
		t.Errorf("RegisterInstance = %v, want 集群名 error", err)
	}
}

// TestServiceInstanceJSONMatchesCppContract 锁住 C++ glaze 与 Go encoding/json
// 的字段集合与顺序：两侧都写出全部 11 个字段，不省略空值。
func TestServiceInstanceJSONMatchesCppContract(t *testing.T) {
	in := ServiceInstance{
		Service:   "login",
		AppType:   5,
		Instance:  1,
		Group:     -1,
		HTTPAddr:  "192.168.31.124:18500",
		AdminAddr: "192.168.31.124:18500", // Go 管理端点挂在 go_http 上
	}
	const want = `{"service":"login","app_type":5,"instance":1,"group":-1,"tcp_addr":"","kcp_addr":"","http_addr":"192.168.31.124:18500","admin_addr":"192.168.31.124:18500","load":0,"capacity":0,"weight":0}`
	got, err := EncodeServiceInstance(in)
	if err != nil {
		t.Fatalf("EncodeServiceInstance: %v", err)
	}
	if got != want {
		t.Fatalf("JSON 与 C++ 契约不一致:\n got: %s\nwant: %s", got, want)
	}
	out, err := DecodeServiceInstance(want)
	if err != nil {
		t.Fatalf("DecodeServiceInstance: %v", err)
	}
	if !reflect.DeepEqual(out, in) {
		t.Errorf("往返不一致: %+v", out)
	}

	// C++ ServiceRegistry 写出的真实形态（tcp/admin/load/capacity/weight 有值）。
	const cpp = `{"service":"game","app_type":2,"instance":1,"group":1,"tcp_addr":"192.168.31.124:11200","kcp_addr":"","http_addr":"","admin_addr":"192.168.31.124:30200","load":4,"capacity":1000,"weight":2}`
	fromCpp, err := DecodeServiceInstance(cpp)
	if err != nil {
		t.Fatalf("解码 C++ 注册值失败: %v", err)
	}
	if fromCpp.Service != "game" || fromCpp.TCPAddr != "192.168.31.124:11200" ||
		fromCpp.Load != 4 || fromCpp.Capacity != 1000 || fromCpp.Weight != 2 {
		t.Errorf("C++ 注册值字段丢失: %+v", fromCpp)
	}
}

func TestServiceInstanceValidation(t *testing.T) {
	invalid := []ServiceInstance{
		{},
		{Service: "game", AppType: 0, Instance: 1},
		{Service: "game", AppType: 2, Instance: 0},
	}
	for _, in := range invalid {
		if _, err := EncodeServiceInstance(in); err == nil {
			t.Errorf("EncodeServiceInstance(%+v) 应失败", in)
		}
	}
	for _, raw := range []string{
		"not json",
		"{}",
		`{"service":"game","app_type":0,"instance":1}`,
		"http://192.168.31.124:18500", // 旧的纯字符串注册值，统一后应被拒绝
	} {
		if _, err := DecodeServiceInstance(raw); err == nil {
			t.Errorf("DecodeServiceInstance(%q) 应失败", raw)
		}
	}
}

func TestRegisterInstanceNilClient(t *testing.T) {
	var c *Client
	if _, err := c.RegisterInstance(context.Background(),
		ServiceInstance{Service: "login", AppType: 5, Instance: 1}, 10); err != ErrNotConnected {
		t.Errorf("RegisterInstance = %v, want ErrNotConnected", err)
	}
	if _, err := EncodeServiceInstance(ServiceInstance{}); err == nil ||
		!strings.Contains(err.Error(), "字段非法") {
		t.Errorf("非法实例应先被校验拒绝，得到 %v", err)
	}
}

// TestIntegrationRegisterInstance 用真实 etcd 验证结构化值 + 主键/组键双写；
// 未设置 SVC_TEST_ETCD_URL 时跳过。
func TestIntegrationRegisterInstance(t *testing.T) {
	raw := os.Getenv("SVC_TEST_ETCD_URL")
	if raw == "" {
		t.Skip("未设置 SVC_TEST_ETCD_URL，跳过 etcd 集成测试")
	}
	c, err := Connect(context.Background(), Options{
		Endpoints:   NormalizeEndpoints(raw),
		DialTimeout: 2 * time.Second,
		Cluster:     "win_dev",
	})
	if err != nil {
		t.Fatalf("Connect: %v", err)
	}
	defer c.Close()

	inst := ServiceInstance{
		Service: "game", AppType: 2, Instance: 98, Group: 1,
		TCPAddr: "127.0.0.1:11298", Load: 7, Capacity: 1000, Weight: 2,
	}
	stop, err := c.RegisterInstance(context.Background(), inst, 10)
	if err != nil {
		t.Fatalf("RegisterInstance: %v", err)
	}
	defer stop()
	for _, key := range InstanceKeys("win_dev", inst) {
		value, found, err := c.Get(context.Background(), key)
		if err != nil || !found {
			t.Fatalf("键 %s 未注册: found=%v err=%v", key, found, err)
		}
		decoded, err := DecodeServiceInstance(value)
		if err != nil || decoded.Service != "game" || decoded.Load != 7 {
			t.Errorf("键 %s 的值不可解码: %q err=%v", key, value, err)
		}
	}
}
