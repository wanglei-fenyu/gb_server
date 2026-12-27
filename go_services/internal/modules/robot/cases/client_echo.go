package cases

import (
	"context"
	"fmt"
	"strings"

	"gbserver/go_services/internal/modules/robot"
)

type ClientEchoParams struct {
	Messages    int    `yaml:"messages"`     // 每轮发送条数，默认 3
	Payload     string `yaml:"payload"`      // 消息前缀，默认 "hello from robot"
	PayloadSize int    `yaml:"payload_size"` // >0 时把 payload 补齐/截断到指定字节数
	Trace       *bool  `yaml:"trace"`        // 默认 true：payload 带 run_id / vu / seq
}

type clientEchoCase struct{}

func (clientEchoCase) ID() int         { return IDClientEcho }
func (clientEchoCase) Name() string    { return "client_echo" }
func (clientEchoCase) Requires() []int { return []int{IDConnectGate} }

func (clientEchoCase) Run(ctx context.Context, s *robot.Session, params map[string]any) error {
	var p ClientEchoParams
	if err := robot.DecodeParams(params, &p); err != nil {
		return robot.NewStepError(robot.ErrKindInternal, err)
	}
	if p.Messages <= 0 {
		p.Messages = 3
	}
	if p.Payload == "" {
		p.Payload = "hello from robot"
	}
	trace := p.Trace == nil || *p.Trace
	for i := 0; i < p.Messages; i++ {
		seq := s.NextSeq()
		payload := p.Payload
		if trace {
			payload = fmt.Sprintf("%s #%d run=%s vu=%d seq=%d", payload, i+1, s.RunID, s.VU, seq)
		}
		if p.PayloadSize > 0 {
			if len(payload) >= p.PayloadSize {
				payload = payload[:p.PayloadSize]
			} else {
				payload += strings.Repeat("x", p.PayloadSize-len(payload))
			}
		}
		if err := s.SendEcho(ctx, seq, payload); err != nil {
			return err
		}
	}
	return nil
}

func init() { robot.Register(clientEchoCase{}) }
