package etcdclient

// registry.go — 跨语言服务注册契约，与 C++ common/middleware/etcd 的
// GbServiceInstance / ServiceKey / GroupKey / RegistrationKeys 一一对应。
//
// 键（cluster 由单一环境变量 GB_CLUSTER 决定，Windows / Linux 各用各的命名空间）：
//   /<cluster>/services/<name>/<instance>        → ServiceInstance JSON（必有）
//   /<cluster>/groups/<group>/<name>/<instance>  → 同上（group >= 0 时附加）
// 值：C++ glaze 与 Go encoding/json 都写出全部 11 个字段（不省略空值），
// 字段名与顺序一致，任一侧都能解码另一侧写出的注册值。

import (
	"encoding/json"
	"errors"
	"fmt"
	"strings"
)

// ServiceKeyPrefix 返回集群内服务主键前缀：/<cluster>/services/。
func ServiceKeyPrefix(cluster string) string {
	return "/" + cluster + "/services/"
}

// ServicePrefix 返回按服务发现全部实例（不限组）的 watch 前缀：
// /<cluster>/services/<service>/（与 C++ gb::ServicePrefix 一致）。
func ServicePrefix(cluster, service string) string {
	return ServiceKeyPrefix(cluster) + service + "/"
}

// GroupKeyPrefix 返回集群内分组键前缀：/<cluster>/groups/。
func GroupKeyPrefix(cluster string) string {
	return "/" + cluster + "/groups/"
}

// ServiceInstance 是一个服务实例的注册信息，字段与 C++ GbServiceInstance 完全对齐。
// 不要加 omitempty：空字符串与 0 也要写出，否则两侧 value 结构不一致。
type ServiceInstance struct {
	Service   string `json:"service"`
	AppType   int    `json:"app_type"`
	Instance  int    `json:"instance"`
	Group     int    `json:"group"`
	TCPAddr   string `json:"tcp_addr"`
	KCPAddr   string `json:"kcp_addr"`
	HTTPAddr  string `json:"http_addr"`
	AdminAddr string `json:"admin_addr"`
	Load      int    `json:"load"`
	Capacity  int    `json:"capacity"`
	// Weight 机器性能权重：仅 C++ game 用 -w 填写（默认 1），Go 服务固定 0。
	Weight int `json:"weight"`
}

// ServiceKey 生成集群内服务注册键：/<cluster>/services/<service>/<instance>。
func ServiceKey(cluster, service string, instanceID int) string {
	return fmt.Sprintf("%s%s/%d", ServiceKeyPrefix(cluster), service, instanceID)
}

// GroupKey 生成集群内分组键：/<cluster>/groups/<group>/<service>/<instance>。
func GroupKey(cluster string, group int, service string, instanceID int) string {
	return fmt.Sprintf("%s%d/%s/%d", GroupKeyPrefix(cluster), group, service, instanceID)
}

// InstanceKeys 返回本实例需要写入的键：主键必有；group >= 0 时附加组键。
// group < 0 表示未分组，不写组键以免产生 /<cluster>/groups/-1/... 脏键（与 C++ RegistrationKeys 一致）。
func InstanceKeys(cluster string, inst ServiceInstance) []string {
	keys := []string{ServiceKey(cluster, inst.Service, inst.Instance)}
	if inst.Group >= 0 {
		keys = append(keys, GroupKey(cluster, inst.Group, inst.Service, inst.Instance))
	}
	return keys
}

// validateInstance 与 C++ DecodeServiceInstance 的合法性判定一致。
func validateInstance(inst ServiceInstance) error {
	if strings.TrimSpace(inst.Service) == "" || inst.AppType <= 0 || inst.Instance <= 0 {
		return errors.New("etcdclient: ServiceInstance 字段非法（service/app_type/instance）")
	}
	return nil
}

// EncodeServiceInstance 校验并序列化注册值；格式与 C++ EncodeServiceInstance 一致。
func EncodeServiceInstance(in ServiceInstance) (string, error) {
	if err := validateInstance(in); err != nil {
		return "", err
	}
	b, err := json.Marshal(in)
	if err != nil {
		return "", fmt.Errorf("etcdclient: 序列化 ServiceInstance 失败: %w", err)
	}
	return string(b), nil
}

// DecodeServiceInstance 解析并校验注册值，可解码 C++ 侧写出的 JSON。
func DecodeServiceInstance(raw string) (ServiceInstance, error) {
	var out ServiceInstance
	if err := json.Unmarshal([]byte(raw), &out); err != nil {
		return ServiceInstance{}, fmt.Errorf("etcdclient: 解析 ServiceInstance 失败: %w", err)
	}
	if err := validateInstance(out); err != nil {
		return ServiceInstance{}, err
	}
	return out, nil
}
