package cases

import (
	"context"
	"fmt"

	"gbserver/go_services/internal/modules/robot"
)

type SceneActionParams struct {
	Messages int    `yaml:"messages"` // 每轮动作条数，默认 1
	Payload  string `yaml:"payload"`  // 默认 "scene action from robot"
	Trace    *bool  `yaml:"trace"`    // 默认 true：payload 带 run_id / vu / seq
}

type sceneActionCase struct{}

func (sceneActionCase) ID() int         { return IDSceneAction }
func (sceneActionCase) Name() string    { return "scene_action" }
func (sceneActionCase) Requires() []int { return []int{IDSceneEnter} }

func (sceneActionCase) Run(ctx context.Context, s *robot.Session, params map[string]any) error {
	var p SceneActionParams
	if err := robot.DecodeParams(params, &p); err != nil {
		return robot.NewStepError(robot.ErrKindInternal, err)
	}
	if p.Messages <= 0 {
		p.Messages = 1
	}
	if p.Payload == "" {
		p.Payload = "scene action from robot"
	}
	trace := p.Trace == nil || *p.Trace
	for i := 0; i < p.Messages; i++ {
		payload := p.Payload
		if trace {
			payload = fmt.Sprintf("%s #%d run=%s vu=%d slice=%d seq=%d",
				payload, i+1, s.RunID, s.VU, s.SliceID, s.NextSeq())
		}
		if err := s.SceneAction(ctx, payload); err != nil {
			return err
		}
	}
	return nil
}

func init() { robot.Register(sceneActionCase{}) }
