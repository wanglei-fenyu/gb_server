package cases

import (
	"context"

	"gbserver/go_services/internal/modules/robot"
)

type heartbeatCase struct{}

func (heartbeatCase) ID() int         { return IDHeartbeat }
func (heartbeatCase) Name() string    { return "heartbeat" }
func (heartbeatCase) Requires() []int { return []int{IDConnectGate} }

func (heartbeatCase) Run(ctx context.Context, s *robot.Session, _ map[string]any) error {
	return s.PingPong(ctx)
}

func init() { robot.Register(heartbeatCase{}) }
