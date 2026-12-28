package robot

import (
	"crypto/rand"
	"encoding/hex"
	"errors"
	"fmt"
	"os"
	"strconv"
	"strings"
	"time"

	"gopkg.in/yaml.v3"
)

// Config 是 resource/config/robot.yml 的完整结构。
type Config struct {
	Target      TargetConfig                  `yaml:"target"`
	Run         RunConfig                     `yaml:"run"`
	Accounts    AccountConfig                 `yaml:"accounts"`
	Load        LoadConfig                    `yaml:"load"`
	KeepAlive   KeepAliveConfig               `yaml:"keep_alive"`
	Timeouts    TimeoutConfig                 `yaml:"timeouts"`
	OnError     ErrorPolicy                   `yaml:"on_error"`
	Report      ReportConfig                  `yaml:"report"`
	Scenarios   map[string][]CaseRef          `yaml:"scenarios"`
	CasesParams map[int]map[string]any        `yaml:"cases_params"`
}

type TargetConfig struct {
	LoginURL string `yaml:"login_url"`
}

type RunConfig struct {
	Name  string    `yaml:"name"`
	Cases []CaseRef `yaml:"cases"`
}

// CaseRef 支持正整数编号（1）与场景引用（@smoke）。
type CaseRef struct {
	ID       int
	Scenario string
	Raw      string
}

func (c *CaseRef) UnmarshalYAML(node *yaml.Node) error {
	if node.Kind != yaml.ScalarNode {
		return fmt.Errorf("用例引用必须是数字或 @场景名")
	}
	v := strings.TrimSpace(node.Value)
	if v == "" {
		return errors.New("用例引用不能为空")
	}
	if strings.HasPrefix(v, "@") {
		name := strings.TrimPrefix(v, "@")
		if name == "" {
			return errors.New("场景引用不能为空")
		}
		c.Scenario, c.Raw = name, v
		return nil
	}
	id, err := strconv.Atoi(v)
	if err != nil || id <= 0 {
		return fmt.Errorf("非法用例引用 %q（应为正整数编号或 @场景名）", v)
	}
	c.ID, c.Raw = id, v
	return nil
}

func (c CaseRef) String() string { return c.Raw }

type AccountConfig struct {
	Mode             string   `yaml:"mode"`              // fixed | range | file | random
	List             []string `yaml:"list"`              // fixed：支持 "user" 或 "user:pass"
	Prefix           string   `yaml:"prefix"`            // range / random 用户名前缀
	Start            int      `yaml:"start"`             // range 起始编号
	End              int      `yaml:"end"`               // range 结束编号（含）
	Pad              int      `yaml:"pad"`               // range 编号补零宽度
	Count            int      `yaml:"count"`             // random 生成账号数
	Password         string   `yaml:"password"`          // 统一密码
	PasswordTemplate string   `yaml:"password_template"` // 支持 ${username}
	File             string   `yaml:"file"`              // file：CSV username,password
}

type LoadConfig struct {
	Concurrency int           `yaml:"concurrency"`
	RampUp      time.Duration `yaml:"ramp_up"`
	Iterations  int           `yaml:"iterations"` // 0 表示按 duration
	Duration    time.Duration `yaml:"duration"`
	ThinkTime   DurationRange `yaml:"think_time"`
	QPSLimit    float64       `yaml:"qps_limit"` // 0 表示不限；否则限制每秒用例执行次数
	ShardIndex  int           `yaml:"shard_index"`
	ShardTotal  int           `yaml:"shard_total"`
}

// DurationRange 支持标量 "200ms" 或区间 ["100ms", "500ms"]。
type DurationRange struct {
	Min time.Duration
	Max time.Duration
}

func (d *DurationRange) UnmarshalYAML(node *yaml.Node) error {
	parse := func(n *yaml.Node) (time.Duration, error) {
		v, err := time.ParseDuration(strings.TrimSpace(n.Value))
		if err != nil {
			return 0, fmt.Errorf("非法时长 %q（应为 Go duration，如 200ms / 2s）: %w", n.Value, err)
		}
		if v < 0 {
			return 0, fmt.Errorf("时长不能为负: %q", n.Value)
		}
		return v, nil
	}
	switch node.Kind {
	case yaml.ScalarNode:
		v, err := parse(node)
		if err != nil {
			return err
		}
		d.Min, d.Max = v, v
		return nil
	case yaml.SequenceNode:
		if len(node.Content) != 2 {
			return errors.New("think_time 区间必须为 [min, max] 两个值")
		}
		lo, err := parse(node.Content[0])
		if err != nil {
			return err
		}
		hi, err := parse(node.Content[1])
		if err != nil {
			return err
		}
		if hi < lo {
			return fmt.Errorf("think_time 上限 %s 小于下限 %s", hi, lo)
		}
		d.Min, d.Max = lo, hi
		return nil
	default:
		return errors.New("think_time 必须是时长或 [min, max] 区间")
	}
}

// KeepAliveConfig 控制常驻在线模式：上线一次后保持 TCP 连接不关闭，
// 定时发心跳（必要时补业务 echo），断线可自动重连，直到时长到期或收到退出信号。
type KeepAliveConfig struct {
	Enabled        bool          `yaml:"enabled"`         // true=常驻在线；false=按 load 一轮轮跑
	PingInterval   time.Duration `yaml:"ping_interval"`   // 保活心跳间隔，默认 5s（须小于服务端 miss 超时）
	EchoInterval   time.Duration `yaml:"echo_interval"`   // 可选业务 echo 间隔，0=保活期间不发 echo
	EchoMessages   int           `yaml:"echo_messages"`   // 每次 echo 条数，0=沿用 cases_params[5].messages
	Reconnect      bool          `yaml:"reconnect"`       // 断线自动重连，默认 true
	ReconnectDelay time.Duration `yaml:"reconnect_delay"` // 重连间隔，默认 3s
}

type TimeoutConfig struct {
	Step  time.Duration `yaml:"step"`
	Total time.Duration `yaml:"total"`
}

type ErrorPolicy struct {
	Policy         string  `yaml:"policy"`           // abort_vu | continue | fail_fast
	ErrorRateStop  float64 `yaml:"error_rate_stop"`   // 0 表示不熔断，否则 0..1
	Retries        int     `yaml:"retries"`           // 用例失败重试次数
	RetryInterval  time.Duration `yaml:"retry_interval"`
}

type ReportConfig struct {
	Interval      time.Duration `yaml:"interval"`
	Format        []string      `yaml:"format"` // console | json
	Output        string        `yaml:"output"` // json 输出路径
	SlowThreshold time.Duration `yaml:"slow_threshold"`
}

// DefaultConfig 给出保守默认值；配置文件按需覆盖。
func DefaultConfig() Config {
	return Config{
		Target: TargetConfig{LoginURL: "http://127.0.0.1:18500"},
		Run: RunConfig{Cases: []CaseRef{{ID: 1, Raw: "1"}, {ID: 2, Raw: "2"},
			{ID: 3, Raw: "3"}, {ID: 4, Raw: "4"}, {ID: 5, Raw: "5"}}},
		Accounts: AccountConfig{
			Mode: "fixed", List: []string{"robot"}, Password: "robot_pass",
			Prefix: "robot_", Pad: 4,
		},
		Load: LoadConfig{
			Concurrency: 1, Iterations: 1, ShardTotal: 1,
		},
		KeepAlive: KeepAliveConfig{
			PingInterval: 5 * time.Second,
			Reconnect: true, ReconnectDelay: 3 * time.Second,
		},
		Timeouts: TimeoutConfig{Step: 5 * time.Second},
		OnError:  ErrorPolicy{Policy: "abort_vu", RetryInterval: 200 * time.Millisecond},
		Report:   ReportConfig{Interval: 5 * time.Second, Format: []string{"console"}},
	}
}

// LoadFile 加载 robot.yml，未出现的字段保留 DefaultConfig 的值。
func LoadFile(path string) (Config, error) {
	data, err := os.ReadFile(path)
	if err != nil {
		return Config{}, fmt.Errorf("读取机器人配置 %s 失败: %w", path, err)
	}
	cfg := DefaultConfig()
	if err := yaml.Unmarshal(data, &cfg); err != nil {
		return Config{}, fmt.Errorf("解析机器人配置 %s 失败: %w", path, err)
	}
	return cfg, nil
}

// Plan 是校验并展开后的执行计划。
type Plan struct {
	Cases    []Case
	Accounts []Account
	VUs      int
}

// BuildPlan 校验配置并展开账号与用例（含场景引用与 requires 依赖补齐）。
func BuildPlan(cfg Config, reg *Registry) (*Plan, error) {
	if reg == nil {
		reg = DefaultRegistry
	}
	if err := validateConfig(cfg); err != nil {
		return nil, err
	}
	accounts, err := expandAccounts(cfg.Accounts, cfg.Load.ShardIndex, cfg.Load.ShardTotal)
	if err != nil {
		return nil, err
	}
	if cfg.Load.Concurrency > len(accounts) {
		return nil, fmt.Errorf("并发数 %d 超过可用账号数 %d（请扩大账号范围或降低并发）",
			cfg.Load.Concurrency, len(accounts))
	}
	cases, err := expandCases(cfg.Run.Cases, cfg.Scenarios, reg)
	if err != nil {
		return nil, err
	}
	if cfg.KeepAlive.Enabled {
		cases, err = prepareKeepAliveCases(cases, cfg, reg)
		if err != nil {
			return nil, err
		}
	}
	for id := range cfg.CasesParams {
		if _, ok := reg.Get(id); !ok {
			return nil, fmt.Errorf("cases_params 引用了未知用例编号 %d", id)
		}
	}
	return &Plan{Cases: cases, Accounts: accounts, VUs: cfg.Load.Concurrency}, nil
}

func validateConfig(cfg Config) error {
	if cfg.Target.LoginURL == "" {
		return errors.New("target.login_url 不能为空")
	}
	if cfg.Load.Concurrency <= 0 {
		return errors.New("load.concurrency 必须 >= 1")
	}
	if cfg.Load.RampUp < 0 {
		return errors.New("load.ramp_up 不能为负")
	}
	if cfg.Load.Iterations < 0 {
		return errors.New("load.iterations 不能为负")
	}
	if !cfg.KeepAlive.Enabled && cfg.Load.Duration <= 0 && cfg.Load.Iterations == 0 {
		return errors.New("load.duration 与 load.iterations 必须至少配置一个（常驻模式用 keep_alive.enabled: true）")
	}
	if cfg.KeepAlive.Enabled {
		if cfg.KeepAlive.PingInterval <= 0 || cfg.KeepAlive.PingInterval > 20*time.Second {
			return errors.New("keep_alive.ping_interval 应在 (0, 20s] 之间（服务端 10s × 3 次未心跳会踢掉连接）")
		}
		if cfg.KeepAlive.EchoInterval < 0 {
			return errors.New("keep_alive.echo_interval 不能为负")
		}
		if cfg.KeepAlive.EchoMessages < 0 {
			return errors.New("keep_alive.echo_messages 不能为负")
		}
		if cfg.KeepAlive.ReconnectDelay < 0 {
			return errors.New("keep_alive.reconnect_delay 不能为负")
		}
	}
	if cfg.Load.QPSLimit < 0 {
		return errors.New("load.qps_limit 不能为负")
	}
	if cfg.Load.ShardTotal < 1 || cfg.Load.ShardIndex < 0 || cfg.Load.ShardIndex >= cfg.Load.ShardTotal {
		return fmt.Errorf("load.shard_index(%d)/shard_total(%d) 非法",
			cfg.Load.ShardIndex, cfg.Load.ShardTotal)
	}
	if cfg.Timeouts.Step <= 0 {
		return errors.New("timeouts.step 必须 > 0")
	}
	if cfg.Timeouts.Total < 0 {
		return errors.New("timeouts.total 不能为负")
	}
	switch cfg.OnError.Policy {
	case "abort_vu", "continue", "fail_fast":
	default:
		return fmt.Errorf("on_error.policy %q 非法（应为 abort_vu / continue / fail_fast）", cfg.OnError.Policy)
	}
	if cfg.OnError.ErrorRateStop < 0 || cfg.OnError.ErrorRateStop > 1 {
		return errors.New("on_error.error_rate_stop 应在 0..1 之间")
	}
	if cfg.OnError.Retries < 0 {
		return errors.New("on_error.retries 不能为负")
	}
	if cfg.Report.Interval < 0 {
		return errors.New("report.interval 不能为负")
	}
	for _, f := range cfg.Report.Format {
		if f != "console" && f != "json" {
			return fmt.Errorf("report.format 含未知格式 %q", f)
		}
	}
	return nil
}

func passwordFor(cfg AccountConfig, username string) string {
	if cfg.PasswordTemplate != "" {
		return strings.ReplaceAll(cfg.PasswordTemplate, "${username}", username)
	}
	if cfg.Password != "" {
		return cfg.Password
	}
	return "robot_pass"
}

func expandAccounts(cfg AccountConfig, shardIndex, shardTotal int) ([]Account, error) {
	mode := cfg.Mode
	if mode == "" {
		switch {
		case len(cfg.List) > 0:
			mode = "fixed"
		case cfg.File != "":
			mode = "file"
		case cfg.End > 0:
			mode = "range"
		default:
			return nil, errors.New("accounts.mode 未设置且无法推断")
		}
	}
	var out []Account
	switch mode {
	case "fixed":
		if len(cfg.List) == 0 {
			return nil, errors.New("accounts.list 为空")
		}
		for _, entry := range cfg.List {
			user, pass, hasPass := strings.Cut(entry, ":")
			user = strings.TrimSpace(user)
			if user == "" {
				return nil, errors.New("accounts.list 存在空用户名")
			}
			if !hasPass {
				pass = passwordFor(cfg, user)
			}
			out = append(out, Account{Username: user, Password: pass})
		}
	case "range":
		if cfg.Start < 1 || cfg.End < cfg.Start {
			return nil, fmt.Errorf("accounts 范围非法: start=%d end=%d", cfg.Start, cfg.End)
		}
		if cfg.End-cfg.Start+1 > 1_000_000 {
			return nil, errors.New("accounts 范围超过 1000000 个账号，请缩小范围")
		}
		prefix := cfg.Prefix
		if prefix == "" {
			prefix = "robot_"
		}
		for i := cfg.Start; i <= cfg.End; i++ {
			user := fmt.Sprintf("%s%0*d", prefix, cfg.Pad, i)
			out = append(out, Account{Username: user, Password: passwordFor(cfg, user)})
		}
	case "file":
		if cfg.File == "" {
			return nil, errors.New("accounts.file 未设置")
		}
		data, err := os.ReadFile(cfg.File)
		if err != nil {
			return nil, fmt.Errorf("读取账号文件 %s 失败: %w", cfg.File, err)
		}
		for i, line := range strings.Split(string(data), "\n") {
			line = strings.TrimSpace(line)
			if line == "" || strings.HasPrefix(line, "#") {
				continue
			}
			user, pass, hasPass := strings.Cut(line, ",")
			user = strings.TrimSpace(user)
			if user == "" {
				return nil, fmt.Errorf("账号文件 %s 第 %d 行缺少用户名", cfg.File, i+1)
			}
			if !hasPass || strings.TrimSpace(pass) == "" {
				pass = passwordFor(cfg, user)
			} else {
				pass = strings.TrimSpace(pass)
			}
			out = append(out, Account{Username: user, Password: pass})
		}
		if len(out) == 0 {
			return nil, fmt.Errorf("账号文件 %s 没有可用账号", cfg.File)
		}
	case "random":
		if cfg.Count <= 0 || cfg.Count > 1_000_000 {
			return nil, fmt.Errorf("accounts.count 应在 1..1000000，当前 %d", cfg.Count)
		}
		prefix := cfg.Prefix
		if prefix == "" {
			prefix = "robot_"
		}
		seen := make(map[string]bool, cfg.Count)
		for len(out) < cfg.Count {
			var buf [8]byte
			if _, err := rand.Read(buf[:]); err != nil {
				return nil, err
			}
			user := prefix + hex.EncodeToString(buf[:])
			if seen[user] {
				continue
			}
			seen[user] = true
			out = append(out, Account{Username: user, Password: passwordFor(cfg, user)})
		}
	default:
		return nil, fmt.Errorf("accounts.mode %q 非法（应为 fixed / range / file / random）", mode)
	}
	if shardTotal > 1 {
		sharded := out[:0]
		for i, a := range out {
			if i%shardTotal == shardIndex {
				sharded = append(sharded, a)
			}
		}
		out = sharded
	}
	if len(out) == 0 {
		return nil, fmt.Errorf("分片 %d/%d 后没有可用账号", shardIndex, shardTotal)
	}
	return out, nil
}

// expandCases 展开场景引用，并按每个用例的 Requires 自动补齐前置步骤。
func expandCases(refs []CaseRef, scenarios map[string][]CaseRef, reg *Registry) ([]Case, error) {
	var ids []int
	var flatten func(list []CaseRef, depth int) error
	flatten = func(list []CaseRef, depth int) error {
		if depth > 8 {
			return errors.New("场景引用嵌套过深或存在环")
		}
		for _, ref := range list {
			if ref.Scenario == "" {
				ids = append(ids, ref.ID)
				continue
			}
			sub, ok := scenarios[ref.Scenario]
			if !ok {
				return fmt.Errorf("未知场景 @%s", ref.Scenario)
			}
			if err := flatten(sub, depth+1); err != nil {
				return err
			}
		}
		return nil
	}
	if err := flatten(refs, 0); err != nil {
		return nil, err
	}
	if len(ids) == 0 {
		return nil, errors.New("run.cases 未指定任何用例")
	}

	var ordered []Case
	state := make(map[int]int) // 0 未访问，1 访问中，2 已完成
	var visit func(id int) error
	visit = func(id int) error {
		switch state[id] {
		case 2:
			return nil
		case 1:
			return fmt.Errorf("用例 %d 的 requires 存在环", id)
		}
		c, ok := reg.Get(id)
		if !ok {
			return fmt.Errorf("未知用例编号 %d（可用编号请用 -list 查看）", id)
		}
		state[id] = 1
		for _, req := range c.Requires() {
			if err := visit(req); err != nil {
				return err
			}
		}
		state[id] = 2
		ordered = append(ordered, c)
		return nil
	}
	for _, id := range ids {
		if err := visit(id); err != nil {
			return nil, err
		}
	}
	return ordered, nil
}

// 常驻保活模式复用的内置用例编号。
const (
	caseIDHeartbeat = 4
	caseIDClientEcho = 5
	caseIDDisconnect = 6
)

// prepareKeepAliveCases 校验常驻模式的用例链，并确保心跳（及可选 echo）用例在计划中，
// 这样保活期间的心跳/业务消息和上线步骤统一计入同一份分用例统计。
func prepareKeepAliveCases(cases []Case, cfg Config, reg *Registry) ([]Case, error) {
	has := func(id int) bool {
		for _, c := range cases {
			if c.ID() == id {
				return true
			}
		}
		return false
	}
	if has(caseIDDisconnect) {
		return nil, fmt.Errorf("常驻模式不能包含用例 %d disconnect（连接会被主动关闭）", caseIDDisconnect)
	}
	ensure := func(id int) {
		if has(id) {
			return
		}
		if c, ok := reg.Get(id); ok {
			cases = append(cases, c)
		}
	}
	ensure(caseIDHeartbeat)
	if cfg.KeepAlive.EchoInterval > 0 {
		ensure(caseIDClientEcho)
	}
	return cases, nil
}

// ParseCaseRefs 解析命令行 -cases 逗号分隔的用例引用（如 "1,2,@smoke"）。
func ParseCaseRefs(s string) ([]CaseRef, error) {
	parts := strings.Split(s, ",")
	out := make([]CaseRef, 0, len(parts))
	for _, part := range parts {
		var ref CaseRef
		if err := ref.UnmarshalYAML(&yaml.Node{Kind: yaml.ScalarNode, Value: strings.TrimSpace(part)}); err != nil {
			return nil, err
		}
		out = append(out, ref)
	}
	return out, nil
}
