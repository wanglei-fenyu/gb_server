// Package natsclient 封装与 gb_server 互通的 NATS 客户端：
// 自动处理 30 字节 Meta 头、请求超时、断线重连日志以及优雅排空。
package natsclient

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"log/slog"
	"strings"
	"sync/atomic"
	"time"

	"github.com/nats-io/nats.go"

	"gbserver/go_services/internal/common/protocol"
)

// Handler 处理一条「已解包 Meta」的业务消息。
//
// 约定：
//   - 返回的 body 会带上响应 Meta 原路回复给请求方；若消息不是请求
//     （没有 Reply subject），返回值被忽略。
//   - 业务错误优先编码进响应 proto/json 自身（如 {"code":...,"msg":...}），
//     让 C++ 侧能按契约解析；返回非 nil error 时，本包会记录日志并回复
//     一个最小 JSON 错误体 {"code":500,"msg":"internal error"}，仅作兜底。
//   - body 指向的消息缓冲在 handler 返回后可能被复用，需要异步保存时请自行拷贝。
type Handler func(ctx context.Context, meta protocol.Meta, body []byte) ([]byte, error)

// Metrics 是可选的指标埋点接口（由 metrics.Registry 实现），
// 本包只依赖接口，避免与 Prometheus 具体库耦合。
type Metrics interface {
	IncNatsPublished()
	ObserveNatsCall(seconds float64, result string)
	SetNatsConnected(v float64)
}

// Client 是 *nats.Conn 的薄封装。
type Client struct {
	nc      *nats.Conn
	log     *slog.Logger
	metrics Metrics
	timeout time.Duration
	// cluster 集群标识：业务传入逻辑 subject / 队列组，客户端统一转 wire 形态
	// （subject 前置 `<cluster>.`，队列组前置 `<cluster>-`）；空串表示不加前缀（单测）。
	cluster string
	seq     atomic.Uint64
}

// 可被 errors.Is 匹配的错误类别，HTTP 层据此映射状态码。
var (
	// ErrUnavailable 表示 NATS 当前不可用（未连接或已关闭）。
	ErrUnavailable = errors.New("natsclient: nats 未连接")
	// ErrTimeout 表示请求在超时时间内未收到响应。
	ErrTimeout = errors.New("natsclient: request timeout")
	// ErrNoResponders 表示目标 subject 当前没有订阅者。
	ErrNoResponders = errors.New("natsclient: no responders")
)

// Options 是 Connect 的可选参数。
type Options struct {
	// RequestTimeout 是 Call 未显式指定超时时的默认值。
	RequestTimeout time.Duration
	// Metrics 可选：记录连接状态、发布数与请求时延/结果。
	Metrics Metrics
	// Cluster 集群标识（GB_CLUSTER）：非空时 subject 统一前置 `<cluster>.`，
	// 队列组前置 `<cluster>-`，实现 Windows / Linux 共用 NATS 时的集群隔离。
	Cluster string
}

// wireSubject 把逻辑 subject 转 wire 形态：<cluster>.<subject>。
// _INBOX 开头的系统收件箱主题与空集群保持原样。
func (c *Client) wireSubject(subject string) string {
	if c.cluster == "" || subject == "" || strings.HasPrefix(subject, "_INBOX") {
		return subject
	}
	return c.cluster + "." + subject
}

// wireQueue 把逻辑队列组转 wire 形态：<cluster>-<queue>。
func (c *Client) wireQueue(queue string) string {
	if c.cluster == "" || queue == "" {
		return queue
	}
	return c.cluster + "-" + queue
}

// Connect 建立到 NATS 的连接，启用无限重连（等待 2s、抖动 0.5–2s），
// 与 C++ 侧 cnats 的自动重连配置保持一致。
func Connect(url, name string, log *slog.Logger, opts Options) (*Client, error) {
	timeout := opts.RequestTimeout
	if timeout <= 0 {
		timeout = 2 * time.Second
	}

	nc, err := nats.Connect(url,
		nats.Name(name),
		nats.MaxReconnects(-1),
		nats.ReconnectWait(2*time.Second),
		nats.ReconnectJitter(500*time.Millisecond, 2*time.Second),
		nats.PingInterval(10*time.Second),
		nats.DisconnectErrHandler(func(_ *nats.Conn, err error) {
			if opts.Metrics != nil {
				opts.Metrics.SetNatsConnected(0)
			}
			if err != nil {
				log.Warn("NATS 断开，后台自动重连中", "err", err)
			}
		}),
		nats.ReconnectHandler(func(c *nats.Conn) {
			if opts.Metrics != nil {
				opts.Metrics.SetNatsConnected(1)
			}
			log.Info("NATS 已重连", "url", c.ConnectedUrl())
		}),
		nats.ClosedHandler(func(_ *nats.Conn) {
			if opts.Metrics != nil {
				opts.Metrics.SetNatsConnected(0)
			}
			log.Info("NATS 连接已关闭")
		}),
		nats.ErrorHandler(func(_ *nats.Conn, sub *nats.Subscription, err error) {
			subj := ""
			if sub != nil {
				subj = sub.Subject
			}
			log.Error("NATS 异步错误", "subject", subj, "err", err)
		}),
	)
	if err != nil {
		return nil, fmt.Errorf("连接 NATS %s 失败: %w", url, err)
	}

	log.Info("NATS 已连接", "url", nc.ConnectedUrl(), "server", nc.ConnectedServerName(),
		"cluster", opts.Cluster)
	if opts.Metrics != nil {
		opts.Metrics.SetNatsConnected(1)
	}
	return &Client{nc: nc, log: log, metrics: opts.Metrics, timeout: timeout, cluster: opts.Cluster}, nil
}

// Handle 订阅一个 subject（queue 非空时使用队列组做多实例负载均衡）。
// 回调内自动拆包/封包 Meta，并对 panic 做兜底恢复，避免单条坏消息拖垮进程。
func (c *Client) Handle(subject, queue string, h Handler) (*nats.Subscription, error) {
	cb := func(m *nats.Msg) {
		c.dispatch(m, h)
	}

	wireSubject := c.wireSubject(subject)
	wireQueue := c.wireQueue(queue)
	var (
		sub *nats.Subscription
		err error
	)
	if wireQueue != "" {
		sub, err = c.nc.QueueSubscribe(wireSubject, wireQueue, cb)
	} else {
		sub, err = c.nc.Subscribe(wireSubject, cb)
	}
	if err != nil {
		return nil, fmt.Errorf("订阅 %s 失败: %w", wireSubject, err)
	}
	// 避免慢 handler 导致客户端缓冲堆积丢弃消息：每次最多 64 条在途。
	if err := sub.SetPendingLimits(64, 8*1024*1024); err != nil {
		c.log.Warn("设置订阅挂起上限失败", "subject", wireSubject, "err", err)
	}
	c.log.Info("NATS 已订阅", "subject", wireSubject, "queue", wireQueue)
	return sub, nil
}

func (c *Client) dispatch(m *nats.Msg, h Handler) {
	meta, body, err := protocol.Unwrap(m.Data)
	if err != nil {
		c.log.Error("NATS 消息缺少有效 Meta 头，已丢弃", "subject", m.Subject, "len", len(m.Data), "err", err)
		return
	}

	// 单条消息处理上限：请求场景由调用方超时控制，这里防止一层 handler 卡死。
	ctx, cancel := context.WithTimeout(context.Background(), c.timeout)
	defer cancel()

	resp, herr := func() (out []byte, err error) {
		defer func() {
			if r := recover(); r != nil {
				err = fmt.Errorf("handler panic: %v", r)
			}
		}()
		return h(ctx, meta, body)
	}()

	if m.Reply == "" {
		if herr != nil {
			c.log.Error("NATS 事件处理失败", "subject", m.Subject, "err", herr)
		}
		return
	}

	if herr != nil {
		c.log.Error("NATS 请求处理失败", "subject", m.Subject, "err", herr)
		// 兜底错误体；正式契约建议在响应 proto 中用 code/msg 字段表达业务错误。
		// 未登记的消息编号属于调用方错误，回 400 而不是 500。
		resp = errorEnvelope(errorCodeFor(herr), herr)
	}

	reply := protocol.Wrap(protocol.ReplyMeta(meta), resp)
	if err := m.Respond(reply); err != nil {
		c.log.Warn("NATS 回复失败", "subject", m.Subject, "err", err)
	}
}

// Call 发起同步请求：自动附带 Request Meta、设置超时并拆解响应。
// 使用方应传入从上游 ctx 派生的 context，HTTP handler 里可用 r.Context()。
func (c *Client) Call(ctx context.Context, subject string, msgType uint32, body []byte) (protocol.Meta, []byte, error) {
	start := time.Now()
	observe := func(result string) {
		if c.metrics != nil {
			c.metrics.ObserveNatsCall(time.Since(start).Seconds(), result)
		}
	}
	if c.nc.Status() != nats.CONNECTED {
		observe("unavailable")
		return protocol.Meta{}, nil, ErrUnavailable
	}

	wireSubject := c.wireSubject(subject)
	meta := protocol.Meta{
		Mode:     protocol.ModeRequest,
		Type:     msgType,
		Sequence: c.seq.Add(1),
	}
	msg := nats.NewMsg(wireSubject)
	msg.Data = protocol.Wrap(meta, body)

	respMsg, err := c.nc.RequestMsgWithContext(ctx, msg)
	if err != nil {
		if errors.Is(err, context.DeadlineExceeded) || errors.Is(err, nats.ErrTimeout) {
			observe("timeout")
			return protocol.Meta{}, nil, fmt.Errorf("请求 %s: %w (%v)", subject, ErrTimeout, err)
		}
		if errors.Is(err, nats.ErrNoResponders) {
			observe("no_responders")
			return protocol.Meta{}, nil, fmt.Errorf("请求 %s: %w", subject, ErrNoResponders)
		}
		observe("error")
		return protocol.Meta{}, nil, fmt.Errorf("请求 %s 失败: %w", subject, err)
	}

	respMeta, respBody, err := protocol.Unwrap(respMsg.Data)
	if err != nil {
		observe("error")
		return protocol.Meta{}, nil, fmt.Errorf("响应 %s 解包失败: %w", subject, err)
	}
	observe("ok")
	return respMeta, respBody, nil
}

// Publish 发布一条已构建好的消息（调用方负责设置 meta.Mode）。
func (c *Client) Publish(subject string, meta protocol.Meta, body []byte) error {
	if c.nc.Status() != nats.CONNECTED {
		return ErrUnavailable
	}
	wireSubject := c.wireSubject(subject)
	if err := c.nc.Publish(wireSubject, protocol.Wrap(meta, body)); err != nil {
		return fmt.Errorf("发布 %s 失败: %w", wireSubject, err)
	}
	if c.metrics != nil {
		c.metrics.IncNatsPublished()
	}
	return nil
}

// PublishEvent 发布一条异步事件（mode=Msg，自动填充 sequence）。
func (c *Client) PublishEvent(subject string, msgType uint32, body []byte) error {
	return c.Publish(subject, protocol.Meta{
		Mode:     protocol.ModeMsg,
		Type:     msgType,
		Sequence: c.seq.Add(1),
	}, body)
}

// Ready 供 /readyz 使用：连接处于 CONNECTED 才认为可对外服务。
func (c *Client) Ready() error {
	st := c.nc.Status()
	if st != nats.CONNECTED {
		return fmt.Errorf("nats 状态 %s", st)
	}
	return nil
}

// Status 返回可读的连接状态，用于诊断日志与就绪响应。
func (c *Client) Status() string {
	return c.nc.Status().String()
}

// Close 立即关闭连接（跳过排空），用于启动失败或强制退出路径。
func (c *Client) Close() {
	c.nc.Close()
}

// Drain 进入排空流程：停止接收新消息，处理完在途的回调后关闭连接。
func (c *Client) Drain(ctx context.Context) error {
	done := make(chan error, 1)
	go func() { done <- c.nc.Drain() }()
	select {
	case err := <-done:
		return err
	case <-ctx.Done():
		c.nc.Close()
		return ctx.Err()
	}
}

// errorCodeFor 把 handler 错误映射成兜底响应里的业务码。
func errorCodeFor(err error) int {
	if errors.Is(err, ErrUnknownMessageType) {
		return 400
	}
	return 500
}

func errorEnvelope(code int, err error) []byte {
	b, _ := json.Marshal(struct {
		Code int    `json:"code"`
		Msg  string `json:"msg"`
	}{Code: code, Msg: err.Error()})
	return b
}
