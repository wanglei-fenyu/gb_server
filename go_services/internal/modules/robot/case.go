// Package robot 的用例注册表与错误分类。
//
// 每个用例是一个可独立注册、可组合执行的测试步骤：ID 全局唯一且只增不复用，
// Requires 声明前置步骤，Runner 会按依赖自动补齐。新增用例只需在 cases/ 下
// 增加一个文件并调用 robot.Register 即可，调度器与配置层无需改动。
package robot

import (
	"context"
	"errors"
	"fmt"
	"io"
	"net"
	"sort"
	"strings"
	"syscall"

	"gopkg.in/yaml.v3"
)

// Case 是一个测试步骤。同一个虚拟用户的一轮执行中，所有用例共享同一个 Session。
type Case interface {
	ID() int
	Name() string
	Requires() []int
	Run(ctx context.Context, s *Session, params map[string]any) error
}

// Registry 是编号 → 用例的只读注册表（注册期可变）。
type Registry struct {
	byID   map[int]Case
	byName map[string]Case
}

func NewRegistry() *Registry {
	return &Registry{byID: make(map[int]Case), byName: make(map[string]Case)}
}

// Register 注册一个用例；编号或名字重复直接报错（启动期校验）。
func (r *Registry) Register(c Case) error {
	if c == nil || c.ID() <= 0 || c.Name() == "" {
		return errors.New("robot: 用例 ID 必须为正数且名字非空")
	}
	if prev, ok := r.byID[c.ID()]; ok {
		return fmt.Errorf("robot: 用例编号 %d 重复（%s 与 %s）", c.ID(), prev.Name(), c.Name())
	}
	if prev, ok := r.byName[c.Name()]; ok {
		return fmt.Errorf("robot: 用例名字 %q 重复（编号 %d 与 %d）", c.Name(), prev.ID(), c.ID())
	}
	r.byID[c.ID()] = c
	r.byName[c.Name()] = c
	return nil
}

func (r *Registry) Get(id int) (Case, bool) {
	c, ok := r.byID[id]
	return c, ok
}

func (r *Registry) GetByName(name string) (Case, bool) {
	c, ok := r.byName[name]
	return c, ok
}

// Sorted 返回按编号升序排列的全部用例，供 -list 与校验使用。
func (r *Registry) Sorted() []Case {
	out := make([]Case, 0, len(r.byID))
	for _, c := range r.byID {
		out = append(out, c)
	}
	sort.Slice(out, func(i, j int) bool { return out[i].ID() < out[j].ID() })
	return out
}

// DefaultRegistry 是全局默认注册表，cases 包在 init 中注册用例。
var DefaultRegistry = NewRegistry()

func Register(c Case) {
	if err := DefaultRegistry.Register(c); err != nil {
		panic(err)
	}
}

// DecodeParams 把 YAML 参数映射到用例自己的参数结构体。
func DecodeParams(params map[string]any, dst any) error {
	if len(params) == 0 {
		return nil
	}
	raw, err := yaml.Marshal(params)
	if err != nil {
		return fmt.Errorf("序列化用例参数失败: %w", err)
	}
	if err := yaml.Unmarshal(raw, dst); err != nil {
		return fmt.Errorf("解析用例参数失败: %w", err)
	}
	return nil
}

// 错误分类：用于报告中的错误分布统计与失败定位。
const (
	ErrKindAssert   = "assert"
	ErrKindServer   = "server"
	ErrKindNetwork  = "network"
	ErrKindTimeout  = "timeout"
	ErrKindInternal = "internal"
)

// StepError 给错误打上分类标签，同时保留原始错误供 errors.Is/As 使用。
type StepError struct {
	Kind string
	Err  error
}

func (e *StepError) Error() string { return e.Kind + ": " + e.Err.Error() }
func (e *StepError) Unwrap() error { return e.Err }

func NewStepError(kind string, err error) error {
	if err == nil {
		return nil
	}
	return &StepError{Kind: kind, Err: err}
}

// ClassifyError 判断一次用例失败的类别。
func ClassifyError(err error) string {
	if err == nil {
		return ""
	}
	var se *StepError
	if errors.As(err, &se) && se.Kind != "" {
		return se.Kind
	}
	if errors.Is(err, context.DeadlineExceeded) || errors.Is(err, context.Canceled) {
		return ErrKindTimeout
	}
	var ne net.Error
	if errors.As(err, &ne) && ne.Timeout() {
		return ErrKindTimeout
	}
	if errors.Is(err, io.EOF) || errors.Is(err, io.ErrUnexpectedEOF) ||
		errors.Is(err, io.ErrClosedPipe) || errors.Is(err, net.ErrClosed) || errors.Is(err, syscall.ECONNRESET) ||
		errors.Is(err, syscall.EPIPE) || errors.Is(err, syscall.ECONNABORTED) {
		return ErrKindNetwork
	}
	var opErr *net.OpError
	if errors.As(err, &opErr) {
		return ErrKindNetwork
	}
	msg := strings.ToLower(err.Error())
	switch {
	case strings.Contains(msg, "timeout"), strings.Contains(msg, "i/o timeout"):
		return ErrKindTimeout
	case strings.Contains(msg, "connection refuse"), strings.Contains(msg, "connection reset"),
		strings.Contains(msg, "broken pipe"), strings.Contains(msg, "eof"):
		return ErrKindNetwork
	default:
		return ErrKindInternal
	}
}
