package cases

import (
	"context"

	"gbserver/go_services/internal/modules/robot"
)

type sceneLeaveCase struct{}

func (sceneLeaveCase) ID() int         { return IDSceneLeave }
func (sceneLeaveCase) Name() string    { return "scene_leave" }
func (sceneLeaveCase) Requires() []int { return []int{IDSceneEnter} }

func (sceneLeaveCase) Run(ctx context.Context, s *robot.Session, _ map[string]any) error {
	return s.SceneLeave(ctx)
}

func init() { robot.Register(sceneLeaveCase{}) }
