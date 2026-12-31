package msgids

import (
	"os"
	"path/filepath"
	"strings"
	"testing"

	"gopkg.in/yaml.v3"
)

const (
	realCatalogPath = "../../../../resource/config/message_ids.yml"
	realConfigPath  = "../../../../resource/config/config.yml"
	realProtoGoDir  = "../../../protobuf"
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
	if len(c.Entries) < 10 {
		t.Fatalf("条目过少: %d", len(c.Entries))
	}
	for _, want := range []uint32{10, 11, 20, 21, 23} {
		if !c.IsProtected(want) {
			t.Errorf("编号 %d 应在 protected 集合", want)
		}
	}
	// 清单自校验：跨进程段位字段完整、同段位路由规则一致
	if err := c.ValidateRoutes(4); err != nil {
		t.Fatalf("清单自校验失败: %v", err)
	}
}

// 段位路由不能回流到 config.yml：message_ids.yml 是唯一事实源。
func TestNoDuplicateRoutesInConfig(t *testing.T) {
	data, err := os.ReadFile(realConfigPath)
	if err != nil {
		t.Fatalf("读取 config.yml 失败: %v", err)
	}
	var root map[string]interface{}
	if err := yaml.Unmarshal(data, &root); err != nil {
		t.Fatalf("解析 config.yml 失败: %v", err)
	}
	if _, ok := root["message_routes"]; ok {
		t.Fatal("config.yml 不应再包含 message_routes，段位路由以 message_ids.yml 为准")
	}
	if _, ok := root["message_stride"]; ok {
		t.Fatal("config.yml 不应再包含 message_stride")
	}
	if v, ok := root["virtual_nodes"]; !ok || v != 64 {
		t.Fatalf("virtual_nodes 应只在 config.yml 配一份，且为 64，实际 %v", v)
	}
}

func TestValidateRoutes(t *testing.T) {
	const header = "message_stride: 10000\nmessages:\n"
	cases := []struct {
		name string
		body string
		want string
	}{
		{"规则完整且同段位一致", header +
			"  - {segment: 4, index: 1, name: a, transport: tcp, app: game, group_scoped: true}\n" +
			"  - {segment: 4, index: 2, name: b, transport: tcp, app: game, group_scoped: true}\n" +
			"  - {segment: 6, index: 1, name: c, transport: nats, app: mail, subject: mail.cmd.send}\n", ""},
		{"scene 直连段（gate 不转发）", header +
			"  - {segment: 5, index: 1, name: a, transport: direct, app: scene}\n" +
			"  - {segment: 5, index: 2, name: b, transport: direct, app: scene}\n", ""},
		{"direct 不能配 subject", header +
			"  - {segment: 5, index: 1, name: a, transport: direct, app: scene, subject: scene.req}\n", "subject"},
		{"跨进程段位 transport 非法", header +
			"  - {segment: 4, index: 1, name: a, transport: grpc, app: game}\n", "transport"},
		{"跨进程段位缺 app", header +
			"  - {segment: 4, index: 1, name: a, transport: tcp}\n", "app"},
		{"nats 缺 subject", header +
			"  - {segment: 6, index: 1, name: a, transport: nats, app: mail}\n", "subject"},
		{"同段位规则不一致", header +
			"  - {segment: 6, index: 1, name: a, transport: nats, app: mail, subject: mail.cmd.send}\n" +
			"  - {segment: 6, index: 2, name: b, transport: nats, app: mail, subject: mail.cmd.other}\n", "不一致"},
		{"deprecated 墓碑跳过", header +
			"  - {segment: 6, index: 1, name: a, transport: nats, app: mail, subject: mail.cmd.send}\n" +
			"  - {segment: 6, index: 2, name: old, transport: tcp, app: ghost, deprecated: true}\n", ""},
		{"进程内段不参与校验", header +
			"  - {segment: 0, index: 1, name: ping, transport: internal}\n" +
			"  - {segment: 0, index: 2, name: auth, transport: nats, app: db, subject: db.req}\n", ""},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			f := t.TempDir() + "/ids.yml"
			if err := os.WriteFile(f, []byte(tc.body), 0o644); err != nil {
				t.Fatal(err)
			}
			c, err := Load(f)
			if err != nil {
				t.Fatalf("加载失败: %v", err)
			}
			err = c.ValidateRoutes(4)
			if tc.want == "" {
				if err != nil {
					t.Fatalf("应通过校验，实际: %v", err)
				}
			} else {
				if err == nil || !strings.Contains(err.Error(), tc.want) {
					t.Fatalf("应报含 %q 的错误，实际: %v", tc.want, err)
				}
			}
		})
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
		{"scene_switch", 31, 0},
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
	// proto 已按功能域拆成多个 .proto；Go 侧仍生成到单一 msgpb 包（protobuf/*.pb.go）。
	entries, err := os.ReadDir(realProtoGoDir)
	if err != nil {
		t.Fatalf("读取 Go protobuf 生成目录失败: %v", err)
	}
	var src strings.Builder
	for _, entry := range entries {
		if entry.IsDir() || !strings.HasSuffix(entry.Name(), ".pb.go") {
			continue
		}
		data, err := os.ReadFile(filepath.Join(realProtoGoDir, entry.Name()))
		if err != nil {
			t.Fatalf("读取 Go protobuf 生成物 %s 失败: %v", entry.Name(), err)
		}
		src.Write(data)
	}
	for _, e := range c.Entries {
		if e.Proto == "" {
			continue
		}
		if !strings.Contains(src.String(), "type "+e.Proto+" struct") {
			t.Errorf("清单条目 %s 引用的 proto %s 在 go_services/protobuf/*.pb.go 中不存在", e.Name, e.Proto)
		}
	}
}

func TestSubjectHelpers(t *testing.T) {
	if got := SubjectForGame(1, 2); got != "game.1.2" {
		t.Fatalf("SubjectForGame = %q", got)
	}
	if got := PlayerLoginSubject(1, 2); got != "game.1.2.player.login" {
		t.Fatalf("PlayerLoginSubject = %q", got)
	}
	if !IsGameSubject("game.1.2.player.login") {
		t.Error("应识别为 game 专属通道")
	}
	if IsGameSubject("db.req") {
		t.Error("db 请求 subject 不应被识别为 game 专属通道")
	}
}

// 真实清单里的 subject 必须全部是逻辑名（无集群前缀、无 gb. 历史前缀），
// 且与 Go 常量一致，防止再出现无前缀或写着旧服务名的历史主题。
// 实际 NATS 主题由客户端层统一前置 `<cluster>.`。
func TestCatalogSubjectsFollowNamingSpec(t *testing.T) {
	c := loadReal(t)
	seen := map[string]bool{}
	for _, e := range c.Entries {
		if e.Subject == "" {
			continue
		}
		if strings.HasPrefix(e.Subject, "gb.") {
			t.Errorf("%s 的 subject %q 不应再带历史 gb. 前缀", e.Name, e.Subject)
			continue
		}
		if p := ParseSubject("win_dev." + e.Subject); p.Kind == KindUnknown {
			t.Errorf("%s 的 subject %q 不符合命名规范", e.Name, e.Subject)
		}
		seen[e.Subject] = true
	}
	if len(seen) != 4 {
		t.Errorf("清单应收敛到 4 个 subject（db/mail/chat/scene switch），实际 %d: %v", len(seen), seen)
	}
	for _, tc := range []struct {
		name string
		want string
	}{
		{"auth_register", SubjectDbReq},
		{"auth_login", SubjectDbReq},
		{"player_load", SubjectDbReq},
		{"route_pick", SubjectDbReq},
		{"route_get", SubjectDbReq},
		{"route_set", SubjectDbReq},
		{"route_del", SubjectDbReq},
		{"mail_send", SubjectMailSend},
		{"chat_message", SubjectChatMessage},
		{"scene_switch", SubjectSceneSwitch},
	} {
		e := c.FindByName(tc.name)
		if e == nil {
			t.Errorf("清单缺少条目 %s", tc.name)
			continue
		}
		if e.Subject != tc.want {
			t.Errorf("%s: 清单 subject=%q，Go 常量=%q", tc.name, e.Subject, tc.want)
		}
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
		{"scene_switch", TypeSceneSwitch},
		{"session_verify", TypeSessionVerify},
		{"session_activate", TypeSessionActivate},
		{"game_client_msg", TypeGameClientMsg},
		{"game_client_echo", TypeGameClientEcho},
		{"game_enter_scene", TypeGameEnterScene},
		{"game_enter_scene_resp", TypeGameEnterSceneResp},
		{"game_player_data_get", TypeGamePlayerDataGet},
		{"game_player_data_get_resp", TypeGamePlayerDataGetResp},
		{"game_player_data_set", TypeGamePlayerDataSet},
		{"game_player_data_set_resp", TypeGamePlayerDataSetResp},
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
		{"duplicate name", "message_stride: 10000\nmessages:\n  - {segment: 4, index: 1, name: a}\n  - {segment: 4, index: 2, name: a}\n"},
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
