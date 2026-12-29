package msgids

// NATS subject 命名规范（Go 侧，与 C++ contracts/nats_subject.cpp 同规则）。
//
// 构造器输出逻辑 subject（无集群前缀、无 gb. 前缀），由 natsclient 在
// Handle / Call / Publish 时统一前置 `<cluster>.`（队列组前置 `<cluster>-`）。
// 下方 wire 形态中的 <cluster> 即 config.yml 的 cluster（GB_CLUSTER）。
//
// 共享契约在 tests/fixtures/nats_subjects.yml，两端单测读同一份表：
//
//	fixed               <cluster>.<svc>.<group>.<instance>.<action>
//	any                 <cluster>.<svc>.<action>              （配合队列 <cluster>-<svc>-svc）
//	instance            <cluster>.<svc>.<action>.<instance>    （不带队列组，定向到某实例）
//	broadcast           <cluster>.<svc>.broadcast.<topic>
//	group_broadcast     <cluster>.<svc>.<group>.broadcast.<topic>
//	group_all_broadcast <cluster>.group.<group>.broadcast.<topic>
//
// instance（定向）在现有动作主题后追加一段实例号（1..100），与 any（任意）
// 互不重叠：任意层仍由队列组 <cluster>-<svc>-svc 负载均衡，定向层由各实例订阅自己的
// <svc>.*.<id>，不带队列组。不能用一条 <svc>.<action>.* 的队列订阅同时
// 承担两种语义，否则定向消息会被队列组随机分走，或出现队列组 + 专属订阅
// 各收一份的重复处理。
// 保留词 broadcast / group / all 不得出现在服务名或动作/主题的任意一段；
// 动作/主题任一段都不允许是纯数字，以免与组号、实例号段位混淆。
// 发布端永远发具体 subject，通配符 * / > 只能出现在订阅端：
// * 匹配一段，> 匹配剩余一段或多段（必须是最后一段，故 > 不能用于「动作不定长 + 末尾实例号」），
// 由 ActionSubscribeSubject / AllSubscribeSubject 生成，其余构造器不接受。
// 定向订阅直接用 InstanceSubject 生成的精确 subject 且 queue 传空串。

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
	KindInstance          SubjectKind = "instance"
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

// maxInstanceID 与 config/loader.go 一致：实例号 1..100。
const maxInstanceID = 100

func validSingleToken(token string, allowReserved bool) bool {
	if token == "" || strings.ContainsAny(token, "*>. \t\n\r") {
		return false
	}
	// 动作/主题里不允许纯数字段：数字段位是组号、实例号专用的结构位。
	if allDigits(token) {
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

// validCluster 校验 wire subject 首段集群名（与 config.ValidateClusterName 同规则）。
func validCluster(name string) bool {
	if name == "" || len(name) > 31 || name[0] < 'a' || name[0] > 'z' {
		return false
	}
	for i := 0; i < len(name); i++ {
		c := name[i]
		if !((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_') {
			return false
		}
	}
	return name != "broadcast" && name != "group" && name != "all"
}

// InstancePrefix 生成某组某实例的专属通道前缀（逻辑名，无集群前缀）；非法输入返回空串。
func InstancePrefix(service string, group, instance int) string {
	if !validService(service) || group <= 0 || instance <= 0 {
		return ""
	}
	return fmt.Sprintf("%s.%d.%d", service, group, instance)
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
	// validPath 已拒绝纯数字段，数字段位只能由结构构造器生成。
	if !validService(service) || !validPath(action) {
		return ""
	}
	return service + "." + action
}

// InstanceSubject 生成定向到某个进程实例的 subject（逻辑名，不分组的服务也适用）：
// <svc>.<action>.<instance>，instance 1..100；发布用。
// 定向订阅也用这个精确 subject 且 queue 传空串。
func InstanceSubject(service, action string, instance int) string {
	if !validService(service) || !validPath(action) || instance <= 0 || instance > maxInstanceID {
		return ""
	}
	return fmt.Sprintf("%s.%s.%d", service, action, instance)
}

// ActionSubscribeSubject 生成某动作定向层的旁听订阅 subject（逻辑名，含通配符，仅订阅端可用）：
// <svc>.<action>.*，* 匹配末尾一段实例号；不带队列组时用于监控/审计。
func ActionSubscribeSubject(service, action string) string {
	if !validService(service) || !validPath(action) {
		return ""
	}
	return fmt.Sprintf("%s.%s.*", service, action)
}

// AllSubscribeSubject 生成全类服务旁听订阅 subject（逻辑名，含通配符，仅订阅端可用）。
// 不带队列组时每个订阅者各收一份，用于监控/审计旁路，不参与业务处理。
func AllSubscribeSubject(service string) string {
	if !validService(service) {
		return ""
	}
	return service + ".>"
}

// BroadcastSubject 生成全体某类服务的广播 subject（逻辑名）。
func BroadcastSubject(service, topic string) string {
	if !validService(service) || !validPath(topic) {
		return ""
	}
	return service + ".broadcast." + topic
}

// GroupBroadcastSubject 生成组内某类服务的广播 subject（逻辑名）。
func GroupBroadcastSubject(service string, group int, topic string) string {
	if !validService(service) || group <= 0 || !validPath(topic) {
		return ""
	}
	return fmt.Sprintf("%s.%d.broadcast.%s", service, group, topic)
}

// GroupAllBroadcastSubject 生成组内所有服务的广播 subject（逻辑名）。
func GroupAllBroadcastSubject(group int, topic string) string {
	if group <= 0 || !validPath(topic) {
		return ""
	}
	return fmt.Sprintf("group.%d.broadcast.%s", group, topic)
}

// QueueForService 是全类服务共用的逻辑队列组名；natsclient 会前置集群名为 <cluster>-<svc>-svc。
func QueueForService(service string) string {
	if !validService(service) {
		return ""
	}
	return service + "-svc"
}

// ParseSubject 解析 wire 形态 subject（<cluster>.<svc>...）；不认识或非法返回 KindUnknown。
func ParseSubject(subject string) ParsedSubject {
	unknown := ParsedSubject{Kind: KindUnknown}
	t := strings.Split(subject, ".")
	if len(t) < 3 || !validCluster(t[0]) {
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

	// gb.<svc>.<action...>.<instance>（定向实例，实例号追加在动作路径之后）
	// 放在 group / broadcast / fixed 分支之后、Any 之前：数字结构段位优先，
	// 只有最后一段是 1..100 的实例号且前面是合法动作路径时才算定向。
	if len(t) >= 4 {
		if instance, ok := parsePositiveInt(t[len(t)-1]); ok && instance <= maxInstanceID {
			action := strings.Join(t[2:len(t)-1], ".")
			if validPath(action) {
				return ParsedSubject{Kind: KindInstance, Service: t[1], Instance: instance, Action: action}
			}
		}
	}

	action := strings.Join(t[2:], ".")
	if !validPath(action) {
		return unknown
	}
	return ParsedSubject{Kind: KindAny, Service: t[1], Action: action}
}
