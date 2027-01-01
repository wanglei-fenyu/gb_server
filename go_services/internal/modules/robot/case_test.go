package robot

import (
	"context"
	"errors"
	"io"
	"net"
	"strings"
	"syscall"
	"testing"
)

type stubCase struct {
	id   int
	name string
}

func (c stubCase) ID() int                                             { return c.id }
func (c stubCase) Name() string                                        { return c.name }
func (c stubCase) Requires() []int                                     { return nil }
func (c stubCase) Run(context.Context, *Session, map[string]any) error { return nil }

func TestRegistryRegisterGetSorted(t *testing.T) {
	r := NewRegistry()
	for _, c := range []Case{stubCase{3, "c"}, stubCase{1, "a"}, stubCase{2, "b"}} {
		if err := r.Register(c); err != nil {
			t.Fatalf("Register: %v", err)
		}
	}
	if got, ok := r.Get(2); !ok || got.Name() != "b" {
		t.Errorf("Get(2) = %v, %v", got, ok)
	}
	if got, ok := r.GetByName("c"); !ok || got.ID() != 3 {
		t.Errorf("GetByName(c) = %v, %v", got, ok)
	}
	if _, ok := r.Get(99); ok {
		t.Error("Get(99) 不应存在")
	}
	sorted := r.Sorted()
	for i, c := range sorted {
		if c.ID() != i+1 {
			t.Errorf("Sorted[%d].ID = %d, want %d", i, c.ID(), i+1)
		}
	}
}

func TestRegistryRejectsInvalidAndDuplicate(t *testing.T) {
	r := NewRegistry()
	for _, c := range []Case{nil, stubCase{0, "zero"}, stubCase{-1, "neg"}, stubCase{1, ""}} {
		if err := r.Register(c); err == nil {
			t.Errorf("非法用例 %v 未被拒绝", c)
		}
	}
	if err := r.Register(stubCase{1, "first"}); err != nil {
		t.Fatal(err)
	}
	if err := r.Register(stubCase{1, "second"}); err == nil || !strings.Contains(err.Error(), "编号 1 重复") {
		t.Errorf("重复编号错误 = %v", err)
	}
	if err := r.Register(stubCase{2, "first"}); err == nil || !strings.Contains(err.Error(), "名字") {
		t.Errorf("重复名字错误 = %v", err)
	}
}

func TestDecodeParams(t *testing.T) {
	type params struct {
		Messages int    `yaml:"messages"`
		Payload  string `yaml:"payload"`
		Strict   bool   `yaml:"strict"`
	}
	var p params
	if err := DecodeParams(nil, &p); err != nil {
		t.Fatalf("空参数: %v", err)
	}
	if err := DecodeParams(map[string]any{"messages": 5, "payload": "hello", "strict": true}, &p); err != nil {
		t.Fatalf("DecodeParams: %v", err)
	}
	if p.Messages != 5 || p.Payload != "hello" || !p.Strict {
		t.Errorf("p = %+v", p)
	}
	if err := DecodeParams(map[string]any{"messages": "not-an-int"}, &p); err == nil {
		t.Error("类型错误应返回 error")
	}
}

func TestStepErrorAndClassifyError(t *testing.T) {
	if NewStepError(ErrKindAssert, nil) != nil {
		t.Error("NewStepError(nil) 应返回 nil")
	}
	base := errors.New("boom")
	se := NewStepError(ErrKindServer, base)
	var target *StepError
	if !errors.As(se, &target) || target.Kind != ErrKindServer {
		t.Errorf("StepError = %v", se)
	}
	if !errors.Is(se, base) || !strings.Contains(se.Error(), "server: boom") {
		t.Errorf("Unwrap/Error 异常: %v", se)
	}
	if ClassifyError(nil) != "" {
		t.Error("nil 错误分类应为空")
	}
	cases := []struct {
		err  error
		want string
	}{
		{se, ErrKindServer},
		{context.DeadlineExceeded, ErrKindTimeout},
		{context.Canceled, ErrKindTimeout},
		{io.EOF, ErrKindNetwork},
		{net.ErrClosed, ErrKindNetwork},
		{syscall.ECONNRESET, ErrKindNetwork},
		{errors.New("connection refused"), ErrKindNetwork},
		{errors.New("i/o timeout"), ErrKindTimeout},
		{errors.New("something else"), ErrKindInternal},
	}
	for _, c := range cases {
		if got := ClassifyError(c.err); got != c.want {
			t.Errorf("ClassifyError(%v) = %q, want %q", c.err, got, c.want)
		}
	}
}
