package cases

import (
	"context"
	"errors"

	"gbserver/go_services/internal/modules/robot"
)

type disconnectCase struct{}

func (disconnectCase) ID() int         { return IDDisconnect }
func (disconnectCase) Name() string    { return "disconnect" }
func (disconnectCase) Requires() []int { return []int{IDConnectGate} }

func (disconnectCase) Run(_ context.Context, s *robot.Session, _ map[string]any) error {
	if s.Conn == nil {
		return robot.NewStepError(robot.ErrKindAssert, errors.New("尚未连接 gate"))
	}
	s.Close()
	return nil
}

func init() { robot.Register(disconnectCase{}) }
