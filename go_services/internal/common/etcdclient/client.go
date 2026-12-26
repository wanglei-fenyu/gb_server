// Package etcdclient 提供 Go 侧的 etcd v3 公共模块，对齐 C++ src/middleware/etcd：
// KV 读写、前缀查询、Watch、Lease KeepAlive 服务注册、连接状态探测与优雅关闭。
//
// 与 C++ 一样，etcd 属于可选中间件：未配置 GB_ETCD_URL 时不创建客户端；
// 连接失败只告警不阻断启动（由 lifecycle 决定），指标通过 Metrics 接口上报。
package etcdclient

import (
	"context"
	"errors"
	"fmt"
	"log/slog"
	"strings"
	"sync/atomic"
	"time"

	clientv3 "go.etcd.io/etcd/client/v3"
	"go.uber.org/zap"
)

// ErrNotConnected 表示客户端未初始化或已关闭。
var ErrNotConnected = errors.New("etcdclient: 未连接")

// Metrics 是可选的指标埋点接口（由 metrics.Registry 实现），本包不依赖 Prometheus 具体库。
type Metrics interface {
	SetEtcdConnected(v float64)
	IncEtcdConnectFailures()
	ObserveEtcdOperation(op, result string)
}

// Options 是 Connect 的参数。
type Options struct {
	// Endpoints etcd 地址列表（支持 host:port / http://host:port，逗号分隔拆好后传入）。
	Endpoints []string
	// DialTimeout 连接与就绪探测超时。
	DialTimeout time.Duration
	// Log 结构化日志（*slog.Logger，与其余公共层一致）。
	Log *slog.Logger
	// ZapLogger 底层 zap logger，传给 clientv3.Config.Logger，让 etcd 内部日志走同一套输出。
	ZapLogger *zap.Logger
	// Metrics 可选指标记录器。
	Metrics Metrics
}

// Client 是 *clientv3.Client 的薄封装。
type Client struct {
	cli     *clientv3.Client
	log     *slog.Logger
	metrics Metrics
	closed  atomic.Bool
}

// Event 是一次 Watch 增量事件（已脱离 etcd 内部类型）。
type Event struct {
	Type  string // "put" / "delete"
	Key   string
	Value string
}

// WatchHandler 处理一批增量事件；返回后本包继续读取后续事件。
type WatchHandler func([]Event)

// NormalizeEndpoints 拆分 config.yml 的 etcd.url / GB_ETCD_URL：
// 逗号分隔、去空白与尾随 /，过滤空项。
func NormalizeEndpoints(raw string) []string {
	out := make([]string, 0, 2)
	for _, part := range strings.Split(raw, ",") {
		v := strings.TrimRight(strings.TrimSpace(part), "/")
		if v != "" {
			out = append(out, v)
		}
	}
	return out
}

// ServiceKey 生成服务注册键，与 C++ 侧服务发现约定保持一致。
func ServiceKey(service string, instanceID int) string {
	return fmt.Sprintf("/gb/services/%s/%d", service, instanceID)
}

// Connect 建立 etcd 连接并做一次 Status 就绪探测（clientv3.New 本身是惰性连接）。
func Connect(ctx context.Context, opts Options) (*Client, error) {
	if len(opts.Endpoints) == 0 {
		return nil, errors.New("etcdclient: 未配置 etcd endpoints（检查 GB_ETCD_URL / config.yml 的 etcd.url）")
	}
	timeout := opts.DialTimeout
	if timeout <= 0 {
		timeout = 2 * time.Second
	}
	log := opts.Log
	if log == nil {
		log = slog.Default()
	}

	cli, err := clientv3.New(clientv3.Config{
		Endpoints:   opts.Endpoints,
		DialTimeout: timeout,
		Logger:      opts.ZapLogger,
	})
	if err != nil {
		if opts.Metrics != nil {
			opts.Metrics.IncEtcdConnectFailures()
		}
		return nil, fmt.Errorf("创建 etcd 客户端失败: %w", err)
	}

	probeCtx, cancel := context.WithTimeout(ctx, timeout)
	defer cancel()
	if _, err := cli.Status(probeCtx, opts.Endpoints[0]); err != nil {
		_ = cli.Close()
		if opts.Metrics != nil {
			opts.Metrics.IncEtcdConnectFailures()
			opts.Metrics.SetEtcdConnected(0)
		}
		return nil, fmt.Errorf("连接 etcd %v 失败: %w", opts.Endpoints, err)
	}
	if opts.Metrics != nil {
		opts.Metrics.SetEtcdConnected(1)
	}
	log.Info("etcd 已连接", "endpoints", opts.Endpoints)
	return &Client{cli: cli, log: log, metrics: opts.Metrics}, nil
}

// Ready 做一次轻量 Status 探测，供就绪检查/排障使用。
func (c *Client) Ready(ctx context.Context) error {
	if c == nil || c.closed.Load() {
		return ErrNotConnected
	}
	probeCtx, cancel := context.WithTimeout(ctx, time.Second)
	defer cancel()
	ends := c.cli.Endpoints()
	if len(ends) == 0 {
		return ErrNotConnected
	}
	_, err := c.cli.Status(probeCtx, ends[0])
	return err
}

// Endpoints 返回当前客户端的端点列表。
func (c *Client) Endpoints() []string {
	if c == nil {
		return nil
	}
	return c.cli.Endpoints()
}

func (c *Client) observe(op string, err error) {
	if c.metrics == nil {
		return
	}
	if err != nil {
		c.metrics.ObserveEtcdOperation(op, "error")
		c.metrics.SetEtcdConnected(0)
		return
	}
	c.metrics.ObserveEtcdOperation(op, "ok")
	c.metrics.SetEtcdConnected(1)
}

// Put 写一个键，可通过 opts 传 clientv3.WithLease 等选项。
func (c *Client) Put(ctx context.Context, key, value string, opts ...clientv3.OpOption) error {
	if c == nil || c.closed.Load() {
		return ErrNotConnected
	}
	_, err := c.cli.Put(ctx, key, value, opts...)
	c.observe("put", err)
	return err
}

// Get 读取单个键；found=false 表示键不存在。
func (c *Client) Get(ctx context.Context, key string) (value string, found bool, err error) {
	if c == nil || c.closed.Load() {
		return "", false, ErrNotConnected
	}
	resp, err := c.cli.Get(ctx, key)
	c.observe("get", err)
	if err != nil {
		return "", false, err
	}
	if len(resp.Kvs) == 0 {
		return "", false, nil
	}
	return string(resp.Kvs[0].Value), true, nil
}

// GetPrefix 返回前缀下的全部键值。
func (c *Client) GetPrefix(ctx context.Context, prefix string) (map[string]string, error) {
	if c == nil || c.closed.Load() {
		return nil, ErrNotConnected
	}
	resp, err := c.cli.Get(ctx, prefix, clientv3.WithPrefix())
	c.observe("get_prefix", err)
	if err != nil {
		return nil, err
	}
	out := make(map[string]string, len(resp.Kvs))
	for _, kv := range resp.Kvs {
		out[string(kv.Key)] = string(kv.Value)
	}
	return out, nil
}

// Delete 删除单个键。
func (c *Client) Delete(ctx context.Context, key string) error {
	if c == nil || c.closed.Load() {
		return ErrNotConnected
	}
	_, err := c.cli.Delete(ctx, key)
	c.observe("delete", err)
	return err
}

// Watch 监听一个键（withPrefix=true 时按前缀），回调在独立 goroutine 执行。
// 返回的 stop 函数用于取消监听；ctx 被取消时监听也会结束。
func (c *Client) Watch(ctx context.Context, key string, withPrefix bool, h WatchHandler) (func(), error) {
	if c == nil || c.closed.Load() {
		return nil, ErrNotConnected
	}
	if h == nil {
		return nil, errors.New("etcdclient: WatchHandler 不能为 nil")
	}
	watchCtx, cancel := context.WithCancel(ctx)
	opts := []clientv3.OpOption{}
	if withPrefix {
		opts = append(opts, clientv3.WithPrefix())
	}
	ch := c.cli.Watch(watchCtx, key, opts...)
	go func() {
		for resp := range ch {
			if err := resp.Err(); err != nil {
				c.observe("watch", err)
				c.log.Warn("etcd watch 出错", "key", key, "err", err)
				continue
			}
			events := make([]Event, 0, len(resp.Events))
			for _, ev := range resp.Events {
				events = append(events, Event{
					Type:  strings.ToLower(ev.Type.String()),
					Key:   string(ev.Kv.Key),
					Value: string(ev.Kv.Value),
				})
			}
			c.observe("watch", nil)
			if len(events) > 0 {
				h(events)
			}
		}
		c.log.Info("etcd watch 已结束", "key", key)
	}()
	c.log.Info("etcd watch 已启动", "key", key, "prefix", withPrefix)
	return cancel, nil
}

// Register 用 Lease + KeepAlive 把服务地址注册到 key，返回注销函数（Revoke lease）。
// ttl 单位秒；服务退出时调用返回的 stop，租约到期后键自动删除。
func (c *Client) Register(ctx context.Context, key, value string, ttl int64) (func(), error) {
	if c == nil || c.closed.Load() {
		return nil, ErrNotConnected
	}
	if ttl <= 0 {
		ttl = 10
	}
	lease, err := c.cli.Grant(ctx, ttl)
	c.observe("lease_grant", err)
	if err != nil {
		return nil, fmt.Errorf("申请 etcd lease 失败: %w", err)
	}
	if err := c.Put(ctx, key, value, clientv3.WithLease(lease.ID)); err != nil {
		_, _ = c.cli.Revoke(ctx, lease.ID)
		return nil, fmt.Errorf("注册服务 %s 失败: %w", key, err)
	}
	kaCtx, kaCancel := context.WithCancel(context.Background())
	ka, err := c.cli.KeepAlive(kaCtx, lease.ID)
	c.observe("keepalive", err)
	if err != nil {
		kaCancel()
		_, _ = c.cli.Revoke(ctx, lease.ID)
		return nil, fmt.Errorf("启动 etcd keepalive 失败: %w", err)
	}
	go func() {
		for {
			select {
			case _, ok := <-ka:
				if !ok {
					c.log.Warn("etcd keepalive 已结束，租约将到期", "key", key)
					return
				}
			case <-kaCtx.Done():
				return
			}
		}
	}()
	c.log.Info("etcd 服务已注册", "key", key, "ttl", ttl)
	stop := func() {
		kaCancel()
		revokeCtx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
		defer cancel()
		if _, err := c.cli.Revoke(revokeCtx, lease.ID); err != nil {
			c.log.Warn("etcd 注销服务失败", "key", key, "err", err)
		}
	}
	return stop, nil
}

// Close 关闭底层客户端，幂等；服务退出时调用。
func (c *Client) Close() error {
	if c == nil || !c.closed.CompareAndSwap(false, true) {
		return nil
	}
	if c.metrics != nil {
		c.metrics.SetEtcdConnected(0)
	}
	return c.cli.Close()
}
