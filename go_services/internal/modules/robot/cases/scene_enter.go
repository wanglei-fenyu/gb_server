package cases

import (
	"context"

	"gbserver/go_services/internal/modules/robot"
)

type sceneEnterCase struct{}

func (sceneEnterCase) ID() int         { return IDSceneEnter }
func (sceneEnterCase) Name() string    { return "scene_enter" }
func (sceneEnterCase) Requires() []int { return []int{IDConnectScene} }

// 直连后的第一帧必须携带片 ID（SceneClientMessage.scene_id），
// scene 查「片 ID → Worker」全局映射表完成搬家并注册玩家实体路由后回 ack。
func (sceneEnterCase) Run(ctx context.Context, s *robot.Session, _ map[string]any) error {
	return s.SceneEnter(ctx)
}

func init() { robot.Register(sceneEnterCase{}) }
