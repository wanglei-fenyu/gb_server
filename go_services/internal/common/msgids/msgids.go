// Package msgids 是消息编号清单（res/config/message_ids.yml）的 Go 视图。
//
// 与 C++ 侧 src/network/router/message_catalog.* 语义一致：
//
//	type = segment * message_stride + index
//
// 职责单一：加载 + 校验 + 查询编号、段位、黑名单、protected。
// 段位是否登记由调用方（读 config.yml 的 message_routes）通过 ValidateSegments
// 传入；本包不依赖 config 包，便于独立单测。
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

// 服务间 NATS subject（与 config.yml 的 message_routes、C++ 侧常量表一致）
const (
	SubjectAuthRegister = "gb.auth.register"
	SubjectAuthLogin    = "gb.auth.login"
	SubjectPlayerLoad   = "gb.player.load"
	SubjectRoutePick    = "gb.player.route.pick"
	SubjectRouteGet     = "gb.player.route.get"
	SubjectRouteSet     = "gb.player.route.set"
	SubjectRouteDel     = "gb.player.route.del"
	SubjectMailSend     = "mail.cmd.send"
	SubjectChatMessage  = "chat.cmd.message"
)

// 消息编号常量（与 res/config/message_ids.yml、C++ message_type.h 一致；
// msgids_test.go 会校验真实清单与这些常量逐项相符）。
const (
	TypeHeartbeatPing  = 10
	TypeHeartbeatPong  = 11
	TypeAuthRegister   = 20
	TypeAuthLogin      = 21
	TypePlayerLoad     = 22
	TypeRoutePick      = 23
	TypeRouteGet       = 24
	TypeRouteSet       = 25
	TypeRouteDel       = 26
	TypePlayerLogin    = 27
	TypeGamePlayerOffline  = 29
	TypeScenePlayerOffline = 30
	TypeGameClientMsg  = 40001
	TypeGameClientEcho = 40002
	TypeSceneClientMsg = 50001
	TypeSceneReply     = 50002
	TypeMailSend       = 60001
	TypeChatMessage    = 70001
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
	Stride       int
	VirtualNodes int
	Entries      []Entry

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
	Stride       int        `yaml:"message_stride"`
	VirtualNodes int        `yaml:"virtual_nodes"`
	Protected    []uint32   `yaml:"protected"`
	Messages     []rawEntry `yaml:"messages"`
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
	if raw.VirtualNodes < 1 || raw.VirtualNodes > 4096 {
		return nil, fmt.Errorf("virtual_nodes 非法 %d", raw.VirtualNodes)
	}
	if len(raw.Messages) == 0 {
		return nil, fmt.Errorf("编号清单 %s 的 messages 为空", path)
	}

	c := &Catalog{
		Stride:           raw.Stride,
		VirtualNodes:     raw.VirtualNodes,
		protected:        make(map[uint32]bool),
		byType:           make(map[uint32]*Entry),
		byName:           make(map[string]*Entry),
		blacklistTypes:   make(map[uint32]bool),
		blacklistSegment: make(map[int]bool),
	}
	for _, t := range raw.Protected {
		c.protected[t] = true
	}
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
		if prev, ok := c.byType[e.Type]; ok {
			return nil, fmt.Errorf("编号重复 type=%d（%s 与 %s）", e.Type, prev.Name, e.Name)
		}
		if _, ok := c.byName[e.Name]; ok {
			return nil, fmt.Errorf("name 重复 %s", e.Name)
		}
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

// ValidateSegments 校验所有 segment >= internalSegmentMax 的条目都已登记。
func (c *Catalog) ValidateSegments(registered map[int]bool, internalSegmentMax int) error {
	if internalSegmentMax <= 0 {
		internalSegmentMax = 4
	}
	for _, e := range c.Entries {
		if e.Segment < internalSegmentMax {
			continue
		}
		if !registered[e.Segment] {
			return fmt.Errorf("条目 %s 的段位 %d 未在 config.yml 的 message_routes 登记", e.Name, e.Segment)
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

// SubjectForGame 生成某组某实例 game 的专属 NATS 通道前缀。
func SubjectForGame(group, instance int) string {
	return InstancePrefix("game", group, instance)
}

// PlayerLoginSubject 生成某组某实例 game 的玩家登录通道（C++ GameNatsHandlers 订阅）。
func PlayerLoginSubject(group, instance int) string {
	return FixedSubject("game", group, instance, "player.login")
}

// IsGameSubject 判断 subject 是否属于某组某实例的专属通道。
func IsGameSubject(subject string) bool {
	return strings.HasPrefix(subject, "gb.game.")
}
