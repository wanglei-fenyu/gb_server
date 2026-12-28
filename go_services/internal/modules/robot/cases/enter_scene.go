package cases

import (
	"context"

	"gbserver/go_services/internal/modules/robot"
)

type EnterSceneParams struct {
	// SliceID 为 0 时按 VU 号取片（VU1→片1 …），让并发虚拟用户覆盖多个片；
	// 显式指定时所有 VU 进同一片，用来验证「一片多玩家 / 同片同 Worker」。
	SliceID   uint64 `yaml:"slice_id"`
	SliceType uint32 `yaml:"slice_type"` // 1=大世界区域 2=副本 3=房间 4=对局
}

type enterSceneCase struct{}

func (enterSceneCase) ID() int         { return IDEnterScene }
func (enterSceneCase) Name() string    { return "enter_scene" }
func (enterSceneCase) Requires() []int { return []int{IDConnectGate} }

func (enterSceneCase) Run(ctx context.Context, s *robot.Session, params map[string]any) error {
	var p EnterSceneParams
	if err := robot.DecodeParams(params, &p); err != nil {
		return robot.NewStepError(robot.ErrKindInternal, err)
	}
	sliceID := p.SliceID
	if sliceID == 0 {
		sliceID = uint64(s.VU)
	}
	sliceType := p.SliceType
	if sliceType == 0 {
		sliceType = 1
	}
	if err := s.EnterScene(ctx, sliceID, sliceType); err != nil {
		return err
	}
	s.Log.Info("机器人拿到 scene 直连地址", "vu", s.VU, "slice_id", sliceID,
		"slice_type", sliceType, "kcp_addr", s.SceneAddr, "scene_instance", s.SceneInstance,
		"conv", s.SceneConv, "epoch", s.SceneEpoch)
	return nil
}

func init() { robot.Register(enterSceneCase{}) }
