package natsclient

// 本文件实现 Go 侧的「按 meta.Type 二次分发」：
//   - 主题只负责订阅形态（subject / queue），与 C++ NATS 分片订阅一致；
//   - 30 字节 Meta 解包后，由 meta.Type 决定这条消息交给哪个 handler；
//   - HTTP 是外部协议边界，仍按路径注册回调，不受本文件影响。
//
// 请求/回复边界：入站 Msg / Request 走本表；Response 是请求-回复链路的
// 回包，由 nats.go 的 RequestMsgWithContext 直接唤醒发起方，不进本表。

import (
	"context"
	"errors"
	"fmt"
	"log/slog"
	"sort"
	"sync"

	"github.com/nats-io/nats.go"

	"gbserver/go_services/internal/common/protocol"
)

var (
	// ErrUnknownMessageType 表示收到了清单里没登记的消息编号。
	ErrUnknownMessageType = errors.New("natsclient: 未登记的消息类型")
	// ErrDuplicateMessageType 表示同一编号被重复登记（启动期即可发现的装配错误）。
	ErrDuplicateMessageType = errors.New("natsclient: 消息类型重复登记")
	// ErrInvalidMessageType 表示登记参数非法（编号 0 或空 handler）。
	ErrInvalidMessageType = errors.New("natsclient: 无效的消息类型登记")
)

// Dispatcher 把同一 subject 上的消息按 Meta.Type 分发到不同 Handler。
// Go 服务是单进程 + 队列组多实例，没有 C++ 的多 Worker 分片，
// 因此一张进程级的表就够，不需要按线程槽位拆表。
type Dispatcher struct {
	mu       sync.RWMutex
	handlers map[uint32]Handler
	fallback Handler
	log      *slog.Logger
}

// NewDispatcher 创建分发器；log 可为 nil（用于单测），此时不打印分发日志。
func NewDispatcher(log *slog.Logger) *Dispatcher {
	return &Dispatcher{handlers: make(map[uint32]Handler), log: log}
}

// NewDispatcher 返回绑定到本客户端日志的分发器。
func (c *Client) NewDispatcher() *Dispatcher { return NewDispatcher(c.log) }

// Register 登记「消息编号 → 回调」。重复登记视为装配错误，启动期即返回。
func (d *Dispatcher) Register(msgType uint32, h Handler) error {
	if msgType == 0 || h == nil {
		return fmt.Errorf("%w: type=%d", ErrInvalidMessageType, msgType)
	}
	d.mu.Lock()
	defer d.mu.Unlock()
	if _, exists := d.handlers[msgType]; exists {
		return fmt.Errorf("%w: type=%d", ErrDuplicateMessageType, msgType)
	}
	d.handlers[msgType] = h
	return nil
}

// SetFallback 设置未登记编号的兜底回调，兼容「一个主题只有一种消息」的老用法。
// 精确编号始终优先于兜底回调。
func (d *Dispatcher) SetFallback(h Handler) {
	d.mu.Lock()
	defer d.mu.Unlock()
	d.fallback = h
}

// Types 返回已登记的消息编号（升序），供启动校验与诊断。
func (d *Dispatcher) Types() []uint32 {
	d.mu.RLock()
	defer d.mu.RUnlock()
	out := make([]uint32, 0, len(d.handlers))
	for t := range d.handlers {
		out = append(out, t)
	}
	sort.Slice(out, func(i, j int) bool { return out[i] < out[j] })
	return out
}

// Serve 实现 Handler：解包后的消息按 meta.Type 二次分发。
// 可直接单测，不需要真实 NATS 连接。
func (d *Dispatcher) Serve(ctx context.Context, meta protocol.Meta, body []byte) ([]byte, error) {
	// 回复不进表（正常链路里回包根本不会到达这里，仅作防御）。
	if meta.Mode == protocol.ModeResponse {
		return nil, nil
	}

	d.mu.RLock()
	h := d.handlers[meta.Type]
	fb := d.fallback
	d.mu.RUnlock()
	if h == nil {
		h = fb
	}
	if h == nil {
		return nil, fmt.Errorf("%w: type=%d", ErrUnknownMessageType, meta.Type)
	}
	return h(ctx, meta, body)
}

// HandleDispatcher 用分发器订阅主题：主题决定订阅形态，meta.Type 决定回调。
func (c *Client) HandleDispatcher(subject, queue string, d *Dispatcher) (*nats.Subscription, error) {
	if d == nil {
		return nil, errors.New("natsclient: nil dispatcher")
	}
	return c.Handle(subject, queue, d.Serve)
}
