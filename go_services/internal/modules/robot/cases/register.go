package cases

import (
	"context"

	"gbserver/go_services/internal/modules/robot"
)

type RegisterParams struct {
	Strict bool `yaml:"strict"` // true 时 409（账号已存在）视为失败
}

type registerCase struct{}

func (registerCase) ID() int          { return IDRegister }
func (registerCase) Name() string     { return "register" }
func (registerCase) Requires() []int  { return nil }

func (registerCase) Run(ctx context.Context, s *robot.Session, params map[string]any) error {
	var p RegisterParams
	if err := robot.DecodeParams(params, &p); err != nil {
		return robot.NewStepError(robot.ErrKindInternal, err)
	}
	return s.Register(ctx, p.Strict)
}

func init() { robot.Register(registerCase{}) }
