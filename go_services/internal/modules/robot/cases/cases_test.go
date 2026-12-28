package cases

import (
	"context"
	"errors"
	"testing"

	"gbserver/go_services/internal/modules/robot"
)

func TestDefaultRegistryContainsAllCases(t *testing.T) {
	want := map[int]string{
		IDRegister: "register", IDLogin: "login", IDConnectGate: "connect_gate",
		IDHeartbeat: "heartbeat", IDClientEcho: "client_echo", IDDisconnect: "disconnect",
	}
	if len(robot.DefaultRegistry.Sorted()) != len(want) {
		t.Errorf("注册用例数 = %d, want %d", len(robot.DefaultRegistry.Sorted()), len(want))
	}
	for id, name := range want {
		c, ok := robot.DefaultRegistry.Get(id)
		if !ok {
			t.Errorf("编号 %d (%s) 未注册", id, name)
			continue
		}
		if c.Name() != name {
			t.Errorf("编号 %d 名字 = %q, want %q", id, c.Name(), name)
		}
		byName, ok := robot.DefaultRegistry.GetByName(name)
		if !ok || byName.ID() != id {
			t.Errorf("GetByName(%q) 未对应编号 %d", name, id)
		}
	}
	// 编号只增不复用且连续
	sorted := robot.DefaultRegistry.Sorted()
	for i, c := range sorted {
		if c.ID() != i+1 {
			t.Errorf("Sorted[%d].ID = %d, want %d", i, c.ID(), i+1)
		}
	}
	// Requires 引用的前置编号必须存在，且不构成自依赖/环
	for _, c := range sorted {
		for _, dep := range c.Requires() {
			if dep == c.ID() {
				t.Errorf("%s 自依赖", c.Name())
			}
			if _, ok := robot.DefaultRegistry.Get(dep); !ok {
				t.Errorf("%s 依赖未注册的编号 %d", c.Name(), dep)
			}
		}
	}
	if len((registerCase{}).Requires()) != 0 {
		t.Error("register 不应有前置依赖")
	}
	if got := (clientEchoCase{}).Requires(); len(got) != 1 || got[0] != IDConnectGate {
		t.Errorf("client_echo Requires = %v", got)
	}
}

func TestDisconnectRequiresConnection(t *testing.T) {
	err := disconnectCase{}.Run(context.Background(), &robot.Session{}, nil)
	if err == nil {
		t.Fatal("未连接时应返回错误")
	}
	var se *robot.StepError
	if !errors.As(err, &se) || se.Kind != robot.ErrKindAssert {
		t.Errorf("错误分类 = %v, want assert StepError", err)
	}
}

func TestCaseParamsDecode(t *testing.T) {
	var p ClientEchoParams
	if err := robot.DecodeParams(map[string]any{
		"messages": 2, "payload": "hi", "payload_size": 32, "trace": false,
	}, &p); err != nil {
		t.Fatal(err)
	}
	if p.Messages != 2 || p.Payload != "hi" || p.PayloadSize != 32 || p.Trace == nil || *p.Trace {
		t.Errorf("ClientEchoParams = %+v", p)
	}
	var r RegisterParams
	if err := robot.DecodeParams(map[string]any{"strict": true}, &r); err != nil || !r.Strict {
		t.Errorf("RegisterParams = %+v, err = %v", r, err)
	}
}
