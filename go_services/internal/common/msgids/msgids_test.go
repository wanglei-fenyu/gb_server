package msgids

import (
	"fmt"
	"os"
	"strings"
	"testing"

	"gopkg.in/yaml.v3"
)

const (
	realCatalogPath = "../../../../res/config/message_ids.yml"
	realConfigPath  = "../../../../res/config/config.yml"
	realProtoGoPath = "../../../protobuf/msg.pb.go"
)

func loadReal(t *testing.T) *Catalog {
	t.Helper()
	c, err := Load(realCatalogPath)
	if err != nil {
		t.Fatalf("加载真实编号清单失败: %v", err)
	}
	return c
}

func TestLoadRealCatalog(t *testing.T) {
	c := loadReal(t)
	if c.Stride != 10000 {
		t.Fatalf("stride = %d, want 10000", c.Stride)
	}
	if c.VirtualNodes != 64 {
		t.Fatalf("virtual_nodes = %d, want 64", c.VirtualNodes)
	}
	if len(c.Entries) < 10 {
		t.Fatalf("条目过少: %d", len(c.Entries))
	}
	for _, want := range []uint32{10, 11, 20, 21, 23} {
		if !c.IsProtected(want) {
			t.Errorf("编号 %d 应在 protected 集合", want)
		}
	}

	// config.yml 的 message_routes 登记的段位必须覆盖清单里的跨进程段位
	data, err := os.ReadFile(realConfigPath)
	if err != nil {
		t.Fatalf("读取 config.yml 失败: %v", err)
	}
	var root map[string]interface{}
	if err := yaml.Unmarshal(data, &root); err != nil {
		t.Fatalf("解析 config.yml 失败: %v", err)
	}
	registered := make(map[int]bool)
	// yaml.v3 对整数键解析成 map[interface{}]interface{}，字符串键则是 map[string]interface{}
	mark := func(k string) {
		switch k {
		case "4":
			registered[4] = true
		case "5":
			registered[5] = true
		case "6":
			registered[6] = true
		case "7":
			registered[7] = true
		}
	}
	switch m := root["message_routes"].(type) {
	case map[string]interface{}:
		for k := range m {
			mark(k)
		}
	case map[interface{}]interface{}:
		for k := range m {
			mark(fmt.Sprint(k))
		}
	}
	if err := c.ValidateSegments(registered, 4); err != nil {
		t.Fatalf("段位登记校验失败: %v", err)
	}
}

func TestNumberFormula(t *testing.T) {
	c := loadReal(t)
	cases := []struct {
		name string
		want uint32
		seg  int
	}{
		{"heartbeat_ping", 10, 0},
		{"auth_login", 21, 0},
		{"game_player_offline", 29, 0},
		{"scene_player_offline", 30, 0},
		{"game_client_msg", 40001, 4},
		{"game_client_echo", 40002, 4},
		{"scene_client_msg", 50001, 5},
		{"scene_reply", 50002, 5},
		{"mail_send", 60001, 6},
		{"chat_message", 70001, 7},
	}
	for _, tc := range cases {
		e := c.FindByName(tc.name)
		if e == nil {
			t.Errorf("找不到条目 %s", tc.name)
			continue
		}
		if e.Type != tc.want {
			t.Errorf("%s: type = %d, want %d", tc.name, e.Type, tc.want)
		}
		if c.SegmentOf(e.Type) != tc.seg {
			t.Errorf("%s: segment = %d, want %d", tc.name, c.SegmentOf(e.Type), tc.seg)
		}
		if c.Find(e.Type) != e {
			t.Errorf("%s: Find 与 FindByName 结果不一致", tc.name)
		}
	}
	if c.Find(999999) != nil {
		t.Error("未登记编号应返回 nil")
	}
}

func TestBlacklist(t *testing.T) {
	c := loadReal(t)
	if err := c.ApplyBlacklist([]uint32{10}, nil); err == nil {
		t.Fatal("拉黑 protected 编号应失败")
	}
	if err := c.ApplyBlacklist(nil, []int{0}); err == nil {
		t.Fatal("整段拉黑含 protected 编号的段应失败")
	}
	if err := c.ApplyBlacklist([]uint32{40001}, []int{7}); err != nil {
		t.Fatalf("正常拉黑失败: %v", err)
	}
	if !c.IsBlacklisted(40001) || !c.IsBlacklisted(70001) {
		t.Error("黑名单命中判定不正确")
	}
	if c.IsBlacklisted(10) {
		t.Error("protected 编号不应被拉黑")
	}
	if err := c.ApplyBlacklist(nil, nil); err != nil {
		t.Fatal(err)
	}
	if c.IsBlacklisted(40001) {
		t.Error("重新应用空黑名单应覆盖旧值")
	}
}

func TestProtoNamesExistInGeneratedGo(t *testing.T) {
	c := loadReal(t)
	data, err := os.ReadFile(realProtoGoPath)
	if err != nil {
		t.Fatalf("读取 Go protobuf 生成物失败: %v", err)
	}
	src := string(data)
	for _, e := range c.Entries {
		if e.Proto == "" {
			continue
		}
		if !strings.Contains(src, "type "+e.Proto+" struct") {
			t.Errorf("清单条目 %s 引用的 proto %s 在 msg.pb.go 中不存在", e.Name, e.Proto)
		}
	}
}

func TestSubjectHelpers(t *testing.T) {
	if got := SubjectForGame(1, 2); got != "gb.game.1.2" {
		t.Fatalf("SubjectForGame = %q", got)
	}
	if got := PlayerLoginSubject(1, 2); got != "gb.game.1.2.player.login" {
		t.Fatalf("PlayerLoginSubject = %q", got)
	}
	if !IsGameSubject("gb.game.1.2.player.login") {
		t.Error("应识别为 game 专属通道")
	}
	if IsGameSubject("gb.auth.login") {
		t.Error("auth subject 不应被识别为 game 专属通道")
	}
}

// 常量表必须与真实编号清单逐项一致，避免 Go 侧硬编码编号漂移。
func TestTypeConstantsMatchCatalog(t *testing.T) {
	c := loadReal(t)
	cases := []struct {
		name string
		want uint32
	}{
		{"auth_register", TypeAuthRegister},
		{"auth_login", TypeAuthLogin},
		{"player_load", TypePlayerLoad},
		{"route_pick", TypeRoutePick},
		{"route_get", TypeRouteGet},
		{"route_set", TypeRouteSet},
		{"route_del", TypeRouteDel},
		{"player_login", TypePlayerLogin},
		{"game_player_offline", TypeGamePlayerOffline},
		{"scene_player_offline", TypeScenePlayerOffline},
		{"game_client_msg", TypeGameClientMsg},
		{"game_client_echo", TypeGameClientEcho},
		{"scene_client_msg", TypeSceneClientMsg},
		{"scene_reply", TypeSceneReply},
		{"mail_send", TypeMailSend},
		{"chat_message", TypeChatMessage},
	}
	for _, tc := range cases {
		e := c.FindByName(tc.name)
		if e == nil {
			t.Errorf("清单缺少条目 %s", tc.name)
			continue
		}
		if e.Type != tc.want {
			t.Errorf("%s: 清单 type=%d，Go 常量=%d", tc.name, e.Type, tc.want)
		}
	}
}

func TestLoadNearConfig(t *testing.T) {
	c, err := LoadNearConfig(realConfigPath)
	if err != nil {
		t.Fatalf("LoadNearConfig 失败: %v", err)
	}
	if c.Stride != 10000 {
		t.Fatalf("stride = %d", c.Stride)
	}
}

func TestLoadRejectsBadCatalog(t *testing.T) {
	cases := []struct {
		name string
		body string
	}{
		{"stride too small", "message_stride: 1\nmessages:\n  - {segment: 0, index: 1, name: a}\n"},
		{"empty messages", "message_stride: 10000\nmessages: []\n"},
		{"duplicate type", "message_stride: 10000\nmessages:\n  - {segment: 4, index: 1, name: a}\n  - {segment: 4, index: 1, name: b}\n"},
		{"index out of range", "message_stride: 100\nmessages:\n  - {segment: 4, index: 100, name: a}\n"},
		{"protected missing", "message_stride: 10000\nprotected: [10]\nmessages:\n  - {segment: 0, index: 1, name: a}\n"},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			f := t.TempDir() + "/ids.yml"
			if err := os.WriteFile(f, []byte(tc.body), 0o644); err != nil {
				t.Fatal(err)
			}
			if _, err := Load(f); err == nil {
				t.Error("应返回错误")
			}
		})
	}
}
