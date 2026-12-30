package robot

import (
	"context"
	"errors"
	"fmt"

	"gbserver/go_services/internal/common/msgids"
	"gbserver/go_services/internal/common/tcpframe"
	msgpb "gbserver/go_services/protobuf"
	"google.golang.org/protobuf/proto"
)

// PlayerDataGet 经 gate 向 game 查询玩家业务数据（MongoDB player_data）。
// 链路：client --TCP--> gate --TCP--> game --MongoDB--> game --> gate --> client。
func (s *Session) PlayerDataGet(ctx context.Context) (*msgpb.PlayerDataGetResp, error) {
	if s.Conn == nil {
		return nil, NewStepError(ErrKindAssert, errors.New("尚未连接 gate"))
	}
	if s.PlayerID == 0 {
		return nil, NewStepError(ErrKindAssert, errors.New("player_data_get 前必须完成登录"))
	}
	if err := s.applyDeadline(ctx); err != nil {
		return nil, NewStepError(frameErrKind(err), err)
	}
	seq := s.NextSeq()
	req := &msgpb.PlayerDataGetReq{PlayerId: s.PlayerID, Sequence: seq, Token: s.Token}
	body, err := proto.Marshal(req)
	if err != nil {
		return nil, NewStepError(ErrKindInternal, err)
	}
	if err := tcpframe.WriteFrame(s.Conn,
		clientMeta(msgids.TypeGamePlayerDataGet, s.PlayerID, seq), body); err != nil {
		return nil, NewStepError(frameErrKind(err), fmt.Errorf("发送 PlayerDataGetReq 失败: %w", err))
	}
	meta, resp, err := tcpframe.ReadFrame(s.Conn)
	if err != nil {
		return nil, NewStepError(frameErrKind(err), fmt.Errorf("读取 PlayerDataGetResp 失败: %w", err))
	}
	if meta.Type != msgids.TypeGamePlayerDataGetResp {
		return nil, NewStepError(ErrKindAssert,
			fmt.Errorf("期望 PlayerDataGetResp type=%d，实际 %d",
				msgids.TypeGamePlayerDataGetResp, meta.Type))
	}
	if err := EnsureProtocolMeta(meta, s.PlayerID); err != nil {
		return nil, err
	}
	var reply msgpb.PlayerDataGetResp
	if err := proto.Unmarshal(resp, &reply); err != nil {
		return nil, NewStepError(ErrKindAssert, fmt.Errorf("解析 PlayerDataGetResp 失败: %w", err))
	}
	if reply.GetCode() != 0 {
		return nil, NewStepError(ErrKindServer,
			fmt.Errorf("game 查询玩家数据失败 code=%d msg=%s",
				reply.GetCode(), reply.GetMessage()))
	}
	if err := Assert(reply.GetPlayerId() == s.PlayerID,
		"PlayerDataGetResp player_id=%d，期望 %d", reply.GetPlayerId(), s.PlayerID); err != nil {
		return nil, err
	}
	if err := Assert(reply.GetSequence() == seq,
		"PlayerDataGetResp sequence=%d，期望 %d", reply.GetSequence(), seq); err != nil {
		return nil, err
	}
	s.PlayerDataExists = reply.GetExists()
	if reply.GetExists() {
		s.PlayerDataLevel = reply.GetLevel()
		s.PlayerDataExp = reply.GetExp()
	}
	return &reply, nil
}

// PlayerDataSet 经 gate 向 game 写入玩家业务数据（upsert：没有文档则创建）。
func (s *Session) PlayerDataSet(ctx context.Context, level int32, exp int64) (*msgpb.PlayerDataSetResp, error) {
	if s.Conn == nil {
		return nil, NewStepError(ErrKindAssert, errors.New("尚未连接 gate"))
	}
	if s.PlayerID == 0 {
		return nil, NewStepError(ErrKindAssert, errors.New("player_data_set 前必须完成登录"))
	}
	if err := s.applyDeadline(ctx); err != nil {
		return nil, NewStepError(frameErrKind(err), err)
	}
	seq := s.NextSeq()
	req := &msgpb.PlayerDataSetReq{PlayerId: s.PlayerID, Sequence: seq, Level: level, Exp: exp, Token: s.Token}
	body, err := proto.Marshal(req)
	if err != nil {
		return nil, NewStepError(ErrKindInternal, err)
	}
	if err := tcpframe.WriteFrame(s.Conn,
		clientMeta(msgids.TypeGamePlayerDataSet, s.PlayerID, seq), body); err != nil {
		return nil, NewStepError(frameErrKind(err), fmt.Errorf("发送 PlayerDataSetReq 失败: %w", err))
	}
	meta, resp, err := tcpframe.ReadFrame(s.Conn)
	if err != nil {
		return nil, NewStepError(frameErrKind(err), fmt.Errorf("读取 PlayerDataSetResp 失败: %w", err))
	}
	if meta.Type != msgids.TypeGamePlayerDataSetResp {
		return nil, NewStepError(ErrKindAssert,
			fmt.Errorf("期望 PlayerDataSetResp type=%d，实际 %d",
				msgids.TypeGamePlayerDataSetResp, meta.Type))
	}
	if err := EnsureProtocolMeta(meta, s.PlayerID); err != nil {
		return nil, err
	}
	var reply msgpb.PlayerDataSetResp
	if err := proto.Unmarshal(resp, &reply); err != nil {
		return nil, NewStepError(ErrKindAssert, fmt.Errorf("解析 PlayerDataSetResp 失败: %w", err))
	}
	if reply.GetCode() != 0 {
		return nil, NewStepError(ErrKindServer,
			fmt.Errorf("game 写入玩家数据失败 code=%d msg=%s",
				reply.GetCode(), reply.GetMessage()))
	}
	if err := Assert(reply.GetPlayerId() == s.PlayerID,
		"PlayerDataSetResp player_id=%d，期望 %d", reply.GetPlayerId(), s.PlayerID); err != nil {
		return nil, err
	}
	if err := Assert(reply.GetSequence() == seq,
		"PlayerDataSetResp sequence=%d，期望 %d", reply.GetSequence(), seq); err != nil {
		return nil, err
	}
	if err := Assert(reply.GetLevel() == level && reply.GetExp() == exp,
		"PlayerDataSetResp level/exp=%d/%d，期望 %d/%d",
		reply.GetLevel(), reply.GetExp(), level, exp); err != nil {
		return nil, err
	}
	return &reply, nil
}
