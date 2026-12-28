package cases

import (
	"context"

	"gbserver/go_services/internal/modules/robot"
)

type connectSceneCase struct{}

func (connectSceneCase) ID() int         { return IDConnectScene }
func (connectSceneCase) Name() string    { return "connect_scene" }
func (connectSceneCase) Requires() []int { return []int{IDEnterScene} }

func (connectSceneCase) Run(ctx context.Context, s *robot.Session, _ map[string]any) error {
	return s.ConnectScene(ctx)
}

func init() { robot.Register(connectSceneCase{}) }
