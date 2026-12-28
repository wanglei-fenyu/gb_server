package lifecycle

import (
	"errors"
	"strings"
	"testing"

	"gbserver/go_services/internal/common/module"
)

// Run 的工厂空值分支在任何 flag / 配置 / 网络操作之前返回，可安全单测。
func TestRunRejectsNilFactory(t *testing.T) {
	err := Run(5, nil)
	if err == nil {
		t.Fatal("Run(nil factory) 应返回错误")
	}
	if !strings.Contains(err.Error(), "模块工厂不能为 nil") {
		t.Errorf("错误信息 = %q", err)
	}
}

func TestFactoryContract(t *testing.T) {
	var f module.Factory = func() module.Module { return &fakeModule{} }
	m := f()
	if m == nil || m.Name() != "fake" {
		t.Fatal("Factory 应返回可用的 Module")
	}
	if err := m.Init(module.Deps{}); !errors.Is(err, errFakeInit) {
		t.Errorf("Init 错误 = %v", err)
	}
}

var errFakeInit = errors.New("fake init")

type fakeModule struct{}

func (*fakeModule) Name() string              { return "fake" }
func (*fakeModule) Init(module.Deps) error    { return errFakeInit }
