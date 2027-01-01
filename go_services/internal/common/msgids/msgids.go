// Package msgids 是消息编号清单（resource/config/message_ids.yml）的 Go 视图。
//
// 与 C++ 侧 common/network/router/message_catalog.* 语义一致：
//
//	type = segment * message_stride + index
//
// 职责单一：加载 + 校验 + 查询编号、段位、黑名单、protected、段位路由。
// 清单本身就是唯一事实源：每条消息的 transport / app / subject / group_scoped
// 即路由规则，ValidateRoutes 做清单自校验，不依赖 config 包，便于独立单测。
package msgids

import (
	"fmt"
	"os"
	"path/filepath"
	"strings"

	"gopkg.in/yaml.v3"
)

// 段位常量（0..3 进程内，gate 不转发；8+ 预留）
const (
	SegmentGame  = 4
	SegmentScene = 5
	SegmentMail  = 6
	SegmentChat  = 7
)

// 服务间 NATS subject（与 message_ids.yml 的 subject 字段、C++ 侧构造器一致）
// 均为逻辑名（无集群前缀，由 natsclient 统一前置 <cluster>.），按 <svc>.<action> 命名，
// db 的 7 个请求编号共用 db.req，按 meta.type 分发。
const (
	SubjectDbReq       = "db.req"
	SubjectMailSend    = "mail.cmd.send"
	SubjectChatMessage = "chat.cmd.message"
	// SubjectSceneSwitch 是跨实例切图的基准主题；实际发布追加目标实例号
	// （InstanceSubject("scene", "switch", id) → scene.switch.<id>）。
	SubjectSceneSwitch = "scene.switch"
)

// 消息编号常量（与 resource/config/message_ids.yml、C++ message_type.h 一致；
// msgids_test.go 会校验真实清单与这些常量逐项相符）。
const (
	TypeHeartbeatPing         = 10
	TypeHeartbeatPong         = 11
	TypeAuthRegister          = 20
	TypeAuthLogin             = 21
	TypePlayerLoad            = 22
	TypeRoutePick             = 23
	TypeRouteGet              = 24
	TypeRouteSet              = 25
	TypeRouteDel              = 26
	TypePlayerLogin           = 27
	TypeGamePlayerOffline     = 29
	TypeScenePlayerOffline    = 30
	TypeSceneSwitch           = 31
	TypeSliceResolve          = 32
	TypeScenePresenceGet      = 33
	TypeScenePresenceBind     = 34
	TypeScenePresenceUnbind   = 35
	TypeSessionVerify         = 36
	TypeSessionActivate       = 37
	TypeGameClientMsg         = 40001
	TypeGameClientEcho        = 40002
	TypeGameEnterScene        = 40003
	TypeGameEnterSceneResp    = 40004
	TypeGamePlayerDataGet     = 40005
	TypeGamePlayerDataGetResp = 40006
	TypeGamePlayerDataSet     = 40007
	TypeGamePlayerDataSetResp = 40008
	TypeSceneClientMsg        = 50001
	TypeSceneReply            = 50002
	TypeMailSend              = 60001
	TypeChatMessage           = 70001
)

// Entry 是清单中的一条消息编号。
type Entry struct {
	Type        uint32
	Segment     int
	Index       int
	Name        string
	Proto       string
	Transport   string // internal / tcp / nats
	App         string
	Subject     string
	GroupScoped bool
	Deprecated  bool
}

// Catalog 是加载后的只读清单（黑名单可运行时应用）。
type Catalog struct {
	Stride  int
	Entries []Entry

	protected        map[uint32]bool
	byType           map[uint32]*Entry
	byName           map[string]*Entry
	blacklistTypes   map[uint32]bool
	blacklistSegment map[int]bool
}

type rawEntry struct {
	Segment     int    `yaml:"segment"`
	Index       int    `yaml:"index"`
	Name        string `yaml:"name"`
	Proto       string `yaml:"proto"`
	Transport   string `yaml:"transport"`
	App         string `yaml:"app"`
	Subject     string `yaml:"subject"`
	GroupScoped bool   `yaml:"group_scoped"`
	Deprecated  bool   `yaml:"deprecated"`
}

type rawCatalog struct {
	Stride    int        `yaml:"message_stride"`
	Protected []uint32   `yaml:"protected"`
	Messages  []rawEntry `yaml:"messages"`
}

// Load 从 message_ids.yml 加载并做自校验。
func Load(path string) (*Catalog, error) {
	data, err := os.ReadFile(path)
	if err != nil {
		return nil, fmt.Errorf("读取编号清单失败: %w", err)
	}
	var raw rawCatalog
	if err := yaml.Unmarshal(data, &raw); err != nil {
		return nil, fmt.Errorf("解析编号清单 %s 失败: %w", path, err)
	}
	if raw.Stride < 2 || raw.Stride > 1_000_000 {
		return nil, fmt.Errorf("message_stride 非法 %d（应为 2..1000000）", raw.Stride)
	}
	if len(raw.Messages) == 0 {
		return nil, fmt.Errorf("编号清单 %s 的 messages 为空", path)
	}

	c := &Catalog{
		Stride:           raw.Stride,
		protected:        make(map[uint32]bool),
		byType:           make(map[uint32]*Entry),
		byName:           make(map[string]*Entry),
		blacklistTypes:   make(map[uint32]bool),
		blacklistSegment: make(map[int]bool),
	}
	for _, t := range raw.Protected {
		c.protected[t] = true
	}
	// 边遍历边查重，不能用最终才填充的 byType/byName 做判重。
	seenType := make(map[uint32]string)
	seenName := make(map[string]bool)
	for _, r := range raw.Messages {
		if r.Name == "" {
			return nil, fmt.Errorf("编号清单存在缺少 name 的条目")
		}
		if r.Segment < 0 {
			return nil, fmt.Errorf("条目 %s 的 segment 非法", r.Name)
		}
		if r.Index < 1 || r.Index >= raw.Stride {
			return nil, fmt.Errorf("条目 %s 的 index %d 越界（应为 1..%d）", r.Name, r.Index, raw.Stride-1)
		}
		wide := int64(r.Segment)*int64(raw.Stride) + int64(r.Index)
		if wide > int64(^uint32(0)) {
			return nil, fmt.Errorf("条目 %s 的 type 超出 uint32", r.Name)
		}
		e := Entry{
			Type: uint32(wide), Segment: r.Segment, Index: r.Index,
			Name: r.Name, Proto: r.Proto, Transport: r.Transport,
			App: r.App, Subject: r.Subject, GroupScoped: r.GroupScoped, Deprecated: r.Deprecated,
		}
		if prev, ok := seenType[e.Type]; ok {
			return nil, fmt.Errorf("编号重复 type=%d（%s 与 %s）", e.Type, prev, e.Name)
		}
		if seenName[e.Name] {
			return nil, fmt.Errorf("name 重复 %s", e.Name)
		}
		seenType[e.Type] = e.Name
		seenName[e.Name] = true
		c.Entries = append(c.Entries, e)
	}
	for i := range c.Entries {
		c.byType[c.Entries[i].Type] = &c.Entries[i]
		c.byName[c.Entries[i].Name] = &c.Entries[i]
	}
	for t := range c.protected {
		if _, ok := c.byType[t]; !ok {
			return nil, fmt.Errorf("protected 编号 %d 未在 messages 登记", t)
		}
	}
	return c, nil
}

// LoadNearConfig 按 config.yml 所在目录定位 message_ids.yml。
func LoadNearConfig(configPath string) (*Catalog, error) {
	return Load(filepath.Join(filepath.Dir(configPath), "message_ids.yml"))
}

// Find 按编号查条目，未登记返回 nil。
func (c *Catalog) Find(t uint32) *Entry {
	if c == nil {
		return nil
	}
	return c.byType[t]
}

// FindByName 按名字查条目。
func (c *Catalog) FindByName(name string) *Entry {
	if c == nil {
		return nil
	}
	return c.byName[name]
}

// SegmentOf 返回编号所属段位，清单未加载时返回 -1。
func (c *Catalog) SegmentOf(t uint32) int {
	if c == nil || c.Stride <= 0 {
		return -1
	}
	return int(t) / c.Stride
}

// ValidateRoutes 做清单自校验（替代原来「清单 vs message_routes 两边比对」）：
// 跨进程段位（segment >= internalSegmentMax，跳过 deprecated 墓碑）字段完整，
// 且同段位内所有条目的 transport/app/subject/group_scoped 必须一致。
func (c *Catalog) ValidateRoutes(internalSegmentMax int) error {
	if internalSegmentMax <= 0 {
		internalSegmentMax = 4
	}
	first := make(map[int]*Entry)
	for i := range c.Entries {
		e := &c.Entries[i]
		if e.Segment < internalSegmentMax || e.Deprecated {
			continue
		}
		if e.Transport != "tcp" && e.Transport != "nats" && e.Transport != "direct" {
			return fmt.Errorf("条目 %s 的 transport %q 非法（跨进程段位需为 tcp/nats/direct）", e.Name, e.Transport)
		}
		if e.App == "" {
			return fmt.Errorf("条目 %s 缺 app", e.Name)
		}
		if e.Transport == "nats" && e.Subject == "" {
			return fmt.Errorf("条目 %s 走 nats 必须配 subject", e.Name)
		}
		// direct = 客户端直连目标服务（scene KCP），gate 不转发，不能配 subject。
		if e.Transport == "direct" && e.Subject != "" {
			return fmt.Errorf("条目 %s 走 direct 时 gate 不转发，不能配 subject", e.Name)
		}
		if a, ok := first[e.Segment]; ok {
			if a.Transport != e.Transport || a.App != e.App ||
				a.Subject != e.Subject || a.GroupScoped != e.GroupScoped {
				return fmt.Errorf("段位 %d 内 %s 与 %s 的路由字段不一致", e.Segment, a.Name, e.Name)
			}
		} else {
			first[e.Segment] = e
		}
	}
	return nil
}

// ApplyBlacklist 应用黑名单（单编号 / 整段）；命中 protected 编号或其所在段直接失败。
func (c *Catalog) ApplyBlacklist(types []uint32, segments []int) error {
	for _, t := range types {
		if c.protected[t] {
			return fmt.Errorf("编号 %d 属于 protected，禁止拉黑", t)
		}
	}
	for _, seg := range segments {
		for t := range c.protected {
			if c.SegmentOf(t) == seg {
				return fmt.Errorf("段位 %d 含 protected 编号，禁止整段拉黑", seg)
			}
		}
	}
	c.blacklistTypes = make(map[uint32]bool)
	c.blacklistSegment = make(map[int]bool)
	for _, t := range types {
		c.blacklistTypes[t] = true
	}
	for _, s := range segments {
		c.blacklistSegment[s] = true
	}
	return nil
}

// IsBlacklisted 判断编号是否被黑名单命中。
func (c *Catalog) IsBlacklisted(t uint32) bool {
	if c == nil {
		return false
	}
	return c.blacklistTypes[t] || c.blacklistSegment[c.SegmentOf(t)]
}

// IsProtected 判断编号是否属于保命集合。
func (c *Catalog) IsProtected(t uint32) bool {
	return c != nil && c.protected[t]
}

// SubjectForGame 生成某组某实例 game 的专属逻辑通道前缀。
func SubjectForGame(group, instance int) string {
	return InstancePrefix("game", group, instance)
}

// PlayerLoginSubject 生成某组某实例 game 的玩家登录通道（C++ GameNatsHandlers 订阅）。
func PlayerLoginSubject(group, instance int) string {
	return FixedSubject("game", group, instance, "player.login")
}

// IsGameSubject 判断逻辑 subject 是否属于 game 服务的专属通道。
func IsGameSubject(subject string) bool {
	return strings.HasPrefix(subject, "game.")
}
