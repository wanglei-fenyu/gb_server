package cases

import (
	"context"

	"gbserver/go_services/internal/modules/robot"
)

type PlayerDataSetParams struct {
	Level *int32 `yaml:"level"` // 设置等级，缺省 5
	Exp   *int64 `yaml:"exp"`   // 设置经验，缺省 100
}

type playerDataSetCase struct{}

func (playerDataSetCase) ID() int         { return IDPlayerDataSet }
func (playerDataSetCase) Name() string    { return "player_data_set" }
func (playerDataSetCase) Requires() []int { return []int{IDConnectGate} }

func (playerDataSetCase) Run(ctx context.Context, s *robot.Session, params map[string]any) error {
	var p PlayerDataSetParams
	if err := robot.DecodeParams(params, &p); err != nil {
		return robot.NewStepError(robot.ErrKindInternal, err)
	}
	level := int32(5)
	if p.Level != nil {
		level = *p.Level
	}
	exp := int64(100)
	if p.Exp != nil {
		exp = *p.Exp
	}
	resp, err := s.PlayerDataSet(ctx, level, exp)
	if err != nil {
		return err
	}
	s.PlayerDataKnown = true
	s.PlayerDataExists = true
	s.PlayerDataLevel = resp.GetLevel()
	s.PlayerDataExp = resp.GetExp()
	s.PlayerDataCreated = resp.GetCreated()
	s.Log.Info("机器人写入玩家数据成功", "vu", s.VU, "player_id", s.PlayerID,
		"level", resp.GetLevel(), "exp", resp.GetExp(), "created", resp.GetCreated())
	return nil
}

func init() { robot.Register(playerDataSetCase{}) }
