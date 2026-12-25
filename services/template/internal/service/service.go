// Package service 是业务逻辑层，不依赖 NATS/HTTP 细节，便于单测与复用。
// 模板只提供一个 Echo 演示实现；接入真实业务（如支付下单）时替换方法体，
// 并把「渠道调用、幂等、落库」等放在这一层或更细的子包里。
package service

import (
	"context"
	"errors"
	"log/slog"
)

// Service 是业务实现集合。字段可注入仓储、渠道客户端等依赖。
type Service struct {
	log *slog.Logger
}

// New 构造业务服务。
func New(log *slog.Logger) *Service {
	return &Service{log: log.With("component", "service")}
}

// ErrEmptyBody 表示请求 body 为空。
var ErrEmptyBody = errors.New("service: body 不能为空")

// Echo 原样返回请求内容，用于验证 NATS 链路与线协议是否对齐。
// 约束：最大长度由调用方（HTTP 层/契约）限制，这里只做非空校验示例。
func (s *Service) Echo(ctx context.Context, body []byte) ([]byte, error) {
	if len(body) == 0 {
		return nil, ErrEmptyBody
	}
	// 真实业务在这里查库/调用渠道。ctx 带超时，注意向下传递。
	_ = ctx
	return body, nil
}

// PublishDemo 触发一条异步事件（演示由 HTTP 请求驱动发往 C++ 的路径）。
func (s *Service) PublishDemo(ctx context.Context, body []byte) error {
	if len(body) == 0 {
		return ErrEmptyBody
	}
	_ = ctx
	s.log.Debug("准备发布演示事件", "bytes", len(body))
	return nil
}
