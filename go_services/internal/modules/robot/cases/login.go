package cases

import (
	"context"

	"gbserver/go_services/internal/modules/robot"
)

type loginCase struct{}

func (loginCase) ID() int         { return IDLogin }
func (loginCase) Name() string    { return "login" }
func (loginCase) Requires() []int { return []int{IDRegister} }

func (loginCase) Run(ctx context.Context, s *robot.Session, _ map[string]any) error {
	return s.Login(ctx)
}

func init() { robot.Register(loginCase{}) }
