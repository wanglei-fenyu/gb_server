package module

import (
	"log/slog"
	"testing"
)

type stubModule struct{ deps Deps }

func (s *stubModule) Name() string { return "stub" }
func (s *stubModule) Init(d Deps) error {
	s.deps = d
	return nil
}

func TestModuleInterfaceAndDeps(t *testing.T) {
	var m Module = &stubModule{}
	if m.Name() != "stub" {
		t.Fatalf("Name() = %q", m.Name())
	}
	deps := Deps{Log: slog.Default()}
	if err := m.Init(deps); err != nil {
		t.Fatalf("Init: %v", err)
	}
	s := m.(*stubModule)
	if s.deps.Log != deps.Log {
		t.Error("Deps.Log 未透传")
	}
	// Etcd 为可选中间件，允许 nil
	if s.deps.Etcd != nil || s.deps.Nats != nil || s.deps.HTTP != nil {
		t.Error("Deps 零值字段应为 nil")
	}
}

func TestFactoryCreatesIndependentInstances(t *testing.T) {
	var f Factory = func() Module { return &stubModule{} }
	a, b := f(), f()
	if a == b {
		t.Error("Factory 每次应创建新实例")
	}
	if err := a.Init(Deps{Log: slog.Default()}); err != nil {
		t.Fatal(err)
	}
	if b.(*stubModule).deps.Log != nil {
		t.Error("实例间状态不应共享")
	}
}
