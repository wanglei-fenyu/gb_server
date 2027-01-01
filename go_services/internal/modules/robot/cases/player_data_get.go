package cases

import (
	"context"

	"gbserver/go_services/internal/modules/robot"
)

type PlayerDataGetParams struct {
	ExpectExists *bool  `yaml:"expect_exists"` // 可选：校验是否存在
	ExpectLevel  int32  `yaml:"expect_level"`  // >0 时校验等级
	ExpectExp    *int64 `yaml:"expect_exp"`    // 可选：校验经验值
}

type playerDataGetCase struct{}

func (playerDataGetCase) ID() int         { return IDPlayerDataGet }
func (playerDataGetCase) Name() string    { return "player_data_get" }
func (playerDataGetCase) Requires() []int { return []int{IDConnectGate} }

func (playerDataGetCase) Run(ctx context.Context, s *robot.Session, params map[string]any) error {
	var p PlayerDataGetParams
	if err := robot.DecodeParams(params, &p); err != nil {
		return robot.NewStepError(robot.ErrKindInternal, err)
	}
	resp, err := s.PlayerDataGet(ctx)
	if err != nil {
		return err
	}
	// 同一会话刚执行过 player_data_set：默认校验读取结果与写入一致。
	if s.PlayerDataKnown {
		if err := robot.Assert(resp.GetExists(),
			"player_data_get 期望存在文档，但 game 返回 exists=false"); err != nil {
			return err
		}
		if err := robot.Assert(resp.GetLevel() == s.PlayerDataLevel && resp.GetExp() == s.PlayerDataExp,
			"player_data_get 读到 level/exp=%d/%d，期望刚写入的 %d/%d",
			resp.GetLevel(), resp.GetExp(), s.PlayerDataLevel, s.PlayerDataExp); err != nil {
			return err
		}
	}
	if p.ExpectExists != nil {
		if err := robot.Assert(resp.GetExists() == *p.ExpectExists,
			"player_data_get exists=%v，期望 %v", resp.GetExists(), *p.ExpectExists); err != nil {
			return err
		}
	}
	if p.ExpectLevel > 0 {
		if err := robot.Assert(resp.GetExists() && resp.GetLevel() == p.ExpectLevel,
			"player_data_get level=%d（exists=%v），期望 %d",
			resp.GetLevel(), resp.GetExists(), p.ExpectLevel); err != nil {
			return err
		}
	}
	if p.ExpectExp != nil {
		if err := robot.Assert(resp.GetExists() && resp.GetExp() == *p.ExpectExp,
			"player_data_get exp=%d（exists=%v），期望 %d",
			resp.GetExp(), resp.GetExists(), *p.ExpectExp); err != nil {
			return err
		}
	}
	s.Log.Info("机器人读取玩家数据成功", "vu", s.VU, "player_id", s.PlayerID,
		"exists", resp.GetExists(), "level", resp.GetLevel(), "exp", resp.GetExp())
	return nil
}

func init() { robot.Register(playerDataGetCase{}) }
