package msgids

// NATS subject 命名规范（Go 侧，与 C++ common/misc/nats_subject.* 同规则）。
//
// 共享契约在 tests/fixtures/nats_subjects.yml，两端单测读同一份表：
//
//	fixed               gb.<svc>.<group>.<instance>.<action>
//	any                 gb.<svc>.<action>              （配合队列 <svc>-svc）
//	broadcast           gb.<svc>.broadcast.<topic>
//	group_broadcast     gb.<svc>.<group>.broadcast.<topic>
//	group_all_broadcast gb.group.<group>.broadcast.<topic>
//
// 保留词 broadcast / group / all 不得出现在服务名或动作/主题的任意一段；
// 通配符 * / > 只能出现在订阅端，构造器不接受。

import (
	"fmt"
	"strconv"
	"strings"
)

// SubjectKind 是 ParseSubject 识别出的地址类型。
type SubjectKind string

const (
	KindUnknown           SubjectKind = "unknown"
	KindFixed             SubjectKind = "fixed"
	KindAny               SubjectKind = "any"
	KindBroadcast         SubjectKind = "broadcast"
	KindGroupBroadcast    SubjectKind = "group_broadcast"
	KindGroupAllBroadcast SubjectKind = "group_all_broadcast"
)

// ParsedSubject 是 subject 的语义拆解结果。
type ParsedSubject struct {
	Kind     SubjectKind
	Service  string
	Group    int
	Instance int
	Action   string
}

// IsReservedToken 判断是否为保留词。
func IsReservedToken(token string) bool {
	return token == "broadcast" || token == "group" || token == "all"
}

func validSingleToken(token string, allowReserved bool) bool {
	if token == "" || strings.ContainsAny(token, "*>. \t\n\r") {
		return false
	}
	return allowReserved || !IsReservedToken(token)
}

func validPath(path string) bool {
	if path == "" {
		return false
	}
	for _, tok := range strings.Split(path, ".") {
		if !validSingleToken(tok, false) {
			return false
		}
	}
	return true
}

func validService(service string) bool { return validSingleToken(service, false) }

func parsePositiveInt(token string) (int, bool) {
	if token == "" || token[0] < '1' || token[0] > '9' {
		return 0, false
	}
	v, err := strconv.Atoi(token)
	if err != nil || v <= 0 || strconv.Itoa(v) != token {
		return 0, false
	}
	return v, true
}

func allDigits(token string) bool {
	if token == "" {
		return false
	}
	for i := 0; i < len(token); i++ {
		if token[i] < '0' || token[i] > '9' {
			return false
		}
	}
	return true
}

// InstancePrefix 生成某组某实例的专属通道前缀；非法输入返回空串。
func InstancePrefix(service string, group, instance int) string {
	if !validService(service) || group <= 0 || instance <= 0 {
		return ""
	}
	return fmt.Sprintf("gb.%s.%d.%d", service, group, instance)
}

// FixedSubject 生成固定实例 subject（有状态服务）。
func FixedSubject(service string, group, instance int, action string) string {
	prefix := InstancePrefix(service, group, instance)
	if prefix == "" || !validPath(action) {
		return ""
	}
	return prefix + "." + action
}

// AnySubject 生成任意实例 subject（无状态服务，配合 QueueForService 队列组）。
func AnySubject(service, action string) string {
	if !validService(service) || !validPath(action) {
		return ""
	}
	first := action
	if i := strings.IndexByte(action, '.'); i >= 0 {
		first = action[:i]
	}
	if allDigits(first) {
		return ""
	}
	return "gb." + service + "." + action
}

// BroadcastSubject 生成全体某类服务的广播 subject。
func BroadcastSubject(service, topic string) string {
	if !validService(service) || !validPath(topic) {
		return ""
	}
	return "gb." + service + ".broadcast." + topic
}

// GroupBroadcastSubject 生成组内某类服务的广播 subject。
func GroupBroadcastSubject(service string, group int, topic string) string {
	if !validService(service) || group <= 0 || !validPath(topic) {
		return ""
	}
	return fmt.Sprintf("gb.%s.%d.broadcast.%s", service, group, topic)
}

// GroupAllBroadcastSubject 生成组内所有服务的广播 subject。
func GroupAllBroadcastSubject(group int, topic string) string {
	if group <= 0 || !validPath(topic) {
		return ""
	}
	return fmt.Sprintf("gb.group.%d.broadcast.%s", group, topic)
}

// QueueForService 是全类服务共用的队列组名（与 SVC_NATS_QUEUE 默认值一致）。
func QueueForService(service string) string {
	if !validService(service) {
		return ""
	}
	return service + "-svc"
}

// ParseSubject 按语法解析新规范 subject；不认识或非法返回 KindUnknown。
func ParseSubject(subject string) ParsedSubject {
	unknown := ParsedSubject{Kind: KindUnknown}
	t := strings.Split(subject, ".")
	if len(t) < 3 || t[0] != "gb" {
		return unknown
	}

	if t[1] == "group" {
		group, ok := parsePositiveInt(t[2])
		if len(t) < 5 || !ok || t[3] != "broadcast" {
			return unknown
		}
		topic := strings.Join(t[4:], ".")
		if !validPath(topic) {
			return unknown
		}
		return ParsedSubject{Kind: KindGroupAllBroadcast, Group: group, Action: topic}
	}

	if !validService(t[1]) {
		return unknown
	}

	if t[2] == "broadcast" {
		if len(t) < 4 {
			return unknown
		}
		topic := strings.Join(t[3:], ".")
		if !validPath(topic) {
			return unknown
		}
		return ParsedSubject{Kind: KindBroadcast, Service: t[1], Action: topic}
	}

	if group, ok := parsePositiveInt(t[2]); ok {
		if len(t) >= 4 && t[3] == "broadcast" {
			if len(t) < 5 {
				return unknown
			}
			topic := strings.Join(t[4:], ".")
			if !validPath(topic) {
				return unknown
			}
			return ParsedSubject{Kind: KindGroupBroadcast, Service: t[1], Group: group, Action: topic}
		}
		if len(t) >= 5 {
			if instance, iok := parsePositiveInt(t[3]); iok {
				action := strings.Join(t[4:], ".")
				if !validPath(action) {
					return unknown
				}
				return ParsedSubject{Kind: KindFixed, Service: t[1], Group: group,
					Instance: instance, Action: action}
			}
		}
		return unknown
	}

	action := strings.Join(t[2:], ".")
	if !validPath(action) || allDigits(t[2]) {
		return unknown
	}
	return ParsedSubject{Kind: KindAny, Service: t[1], Action: action}
}
