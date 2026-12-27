package cases

import (
	"context"

	"gbserver/go_services/internal/modules/robot"
)

type connectGateCase struct{}

func (connectGateCase) ID() int         { return IDConnectGate }
func (connectGateCase) Name() string    { return "connect_gate" }
func (connectGateCase) Requires() []int { return []int{IDLogin} }

func (connectGateCase) Run(ctx context.Context, s *robot.Session, _ map[string]any) error {
	return s.ConnectGate(ctx)
}

func init() { robot.Register(connectGateCase{}) }
