// 共享契约测试：直接读取 tests/fixtures/nats_subjects.yml，与 C++ 单测同一份表。
package msgids

import (
	"os"
	"path/filepath"
	"testing"

	"gopkg.in/yaml.v3"
)

type subjectCase struct {
	Kind     string `yaml:"kind"`
	Service  string `yaml:"service"`
	Group    int    `yaml:"group"`
	Instance int    `yaml:"instance"`
	Action   string `yaml:"action"`
	Expected string `yaml:"expected"`
	Reason   string `yaml:"reason"`
}

type queueCase struct {
	Service  string `yaml:"service"`
	Expected string `yaml:"expected"`
}

type subjectFixture struct {
	Subjects   []subjectCase `yaml:"subjects"`
	Queues     []queueCase   `yaml:"queues"`
	Subscribes []subjectCase `yaml:"subscribes"`
	Invalid    []subjectCase `yaml:"invalid"`
}

func loadSubjectFixture(t *testing.T) subjectFixture {
	t.Helper()
	path := filepath.Join("..", "..", "..", "..", "tests", "fixtures", "nats_subjects.yml")
	data, err := os.ReadFile(path)
	if err != nil {
		t.Fatalf("读取共享契约失败 %s: %v", path, err)
	}
	var f subjectFixture
	if err := yaml.Unmarshal(data, &f); err != nil {
		t.Fatalf("解析共享契约失败: %v", err)
	}
	if len(f.Subjects) == 0 {
		t.Fatal("共享契约没有 subjects 用例")
	}
	return f
}

func buildSubject(c subjectCase) string {
	switch c.Kind {
	case "fixed":
		return FixedSubject(c.Service, c.Group, c.Instance, c.Action)
	case "any":
		return AnySubject(c.Service, c.Action)
	case "instance":
		return InstanceSubject(c.Service, c.Action, c.Instance)
	case "broadcast":
		return BroadcastSubject(c.Service, c.Action)
	case "group_broadcast":
		return GroupBroadcastSubject(c.Service, c.Group, c.Action)
	case "group_all_broadcast":
		return GroupAllBroadcastSubject(c.Group, c.Action)
	default:
		return ""
	}
}

// buildSubscribe 分派订阅端通配 subject 的构造器（subscribes 段）。
func buildSubscribe(c subjectCase) string {
	switch c.Kind {
	case "action":
		return ActionSubscribeSubject(c.Service, c.Action)
	case "all":
		return AllSubscribeSubject(c.Service)
	default:
		return ""
	}
}

func TestSubjectBuildersMatchFixture(t *testing.T) {
	f := loadSubjectFixture(t)
	for _, c := range f.Subjects {
		got := buildSubject(c)
		if got != c.Expected {
			t.Errorf("%s: got %q, want %q", c.Kind, got, c.Expected)
			continue
		}
		p := ParseSubject("win_dev." + got)
		if string(p.Kind) != c.Kind {
			t.Errorf("parse %q: kind=%q, want %q", got, p.Kind, c.Kind)
		}
		if c.Service != "" && (p.Service != c.Service || p.Action != c.Action) {
			t.Errorf("parse %q: service/action=%q/%q, want %q/%q",
				got, p.Service, p.Action, c.Service, c.Action)
		}
		if c.Group != 0 && p.Group != c.Group {
			t.Errorf("parse %q: group=%d, want %d", got, p.Group, c.Group)
		}
		if c.Instance != 0 && p.Instance != c.Instance {
			t.Errorf("parse %q: instance=%d, want %d", got, p.Instance, c.Instance)
		}
	}
	for _, q := range f.Queues {
		if got := QueueForService(q.Service); got != q.Expected {
			t.Errorf("queue(%s)=%q, want %q", q.Service, got, q.Expected)
		}
	}
	for _, c := range f.Subscribes {
		if got := buildSubscribe(c); got != c.Expected {
			t.Errorf("subscribe %s: got %q, want %q", c.Kind, got, c.Expected)
			continue
		}
		// 通配 subject 只能订阅，ParseSubject（发布侧）必须不认识它。
		if p := ParseSubject("win_dev." + c.Expected); p.Kind != KindUnknown {
			t.Errorf("parse subscribe %q: kind=%q, want unknown", c.Expected, p.Kind)
		}
	}
	for _, c := range f.Invalid {
		if got := buildSubject(c); got != "" {
			t.Errorf("invalid case (%s) produced %q, want empty", c.Reason, got)
		}
	}
}

func TestSubjectHelpersMatchCPP(t *testing.T) {
	if got := InstancePrefix("game", 1, 3); got != "game.1.3" {
		t.Errorf("InstancePrefix=%q", got)
	}
	if InstancePrefix("game", 0, 3) != "" || InstancePrefix("group", 1, 3) != "" {
		t.Error("InstancePrefix 应拒绝非法组号/保留词")
	}
	if QueueForService("") != "" || QueueForService("group") != "" {
		t.Error("QueueForService 应拒绝非法服务名")
	}
	for _, tok := range []string{"broadcast", "group", "all"} {
		if !IsReservedToken(tok) {
			t.Errorf("%s 应为保留词", tok)
		}
	}
	if IsReservedToken("game") || IsReservedToken("instance") {
		t.Error("game / instance 不是保留词")
	}
	if got := InstanceSubject("db", "req", 2); got != "db.req.2" {
		t.Errorf("InstanceSubject=%q", got)
	}
	if InstanceSubject("db", "req", 0) != "" || InstanceSubject("db", "req", 101) != "" {
		t.Error("InstanceSubject 应拒绝 1..100 之外的实例号")
	}
	if got := ActionSubscribeSubject("db", "req"); got != "db.req.*" {
		t.Errorf("ActionSubscribeSubject=%q", got)
	}
	if got := AllSubscribeSubject("db"); got != "db.>" {
		t.Errorf("AllSubscribeSubject=%q", got)
	}
	if p := ParseSubject("win_dev.db.req.2"); p.Kind != KindInstance || p.Instance != 2 || p.Action != "req" {
		t.Errorf("parse win_dev.db.req.2: %+v", p)
	}
	if ParseSubject("win_dev.mail.cmd.send.1").Kind != KindInstance {
		t.Error("win_dev.mail.cmd.send.1 应识别为定向实例 subject")
	}
	if ParseSubject("win_dev.db.req.101").Kind != KindUnknown {
		t.Error("超过 100 的实例号不应识别为定向")
	}
	if ParseSubject("win_dev.db.req.*").Kind != KindUnknown || ParseSubject("win_dev.db.>").Kind != KindUnknown {
		t.Error("通配订阅 subject 不应被 ParseSubject 识别")
	}
	if ParseSubject("win_dev.game.1.3").Kind != KindUnknown {
		t.Error("实例前缀不带 action 时不应识别为 Fixed")
	}
	if ParseSubject("win_dev.db.req").Kind != KindAny {
		t.Error("win_dev.db.req 应识别为任意实例 subject")
	}
	if ParseSubject("win_dev.db.2024.report").Kind != KindUnknown {
		t.Error("动作首段为纯数字的 subject 不应按新规范识别")
	}
	// 首段必须是合法集群名：纯数字 / 大写 / 保留词 / 缺集群前缀均不识别
	for _, bad := range []string{"2024.db.req", "Win_dev.db.req", "broadcast.db.req", "db.req"} {
		if ParseSubject(bad).Kind != KindUnknown {
			t.Errorf("ParseSubject(%q) 应返回 KindUnknown", bad)
		}
	}
}
