// db_directory.go — login 本地的在线 db 目录，供 route.pick / route.del 定向寻址。
//
// 数据来源：etcd 的 /<cluster>/services/db/<instance> 注册键（C++ db_server 与 Go 服务
// 共用 etcdclient 注册契约）。键后缀即 db 实例号，值（ServiceInstance JSON）这里不需要。
//
// 行为与边界：
//   - 启动时先 Watch 前缀、再 GetPrefix 拉全量；拉取期间到达的 watch 事件先缓存，
//     全量落地后按顺序回放，避免全量结果覆盖窗口内刚发生的注册/下线。
//   - 每次变更重建不可变快照（实例号升序）；读路径用 atomic.Pointer 无锁加载。
//     一次 route 调用只使用开始时拿到的快照，后续成员变化不影响在途请求。
//   - etcd 未注入、watch/list 失败或目录为空时快照为空，调用方回退 db.req 队列组。
//   - 这里只缓存实例号，不缓存负载/路由；watch 由 Module.Init 启动、Module.Shutdown 停止。
package login

import (
	"context"
	"fmt"
	"log/slog"
	"sort"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"

	"gbserver/go_services/internal/common/etcdclient"
)

// maxDBInstanceID 与 config 的实例号范围、msgids.InstanceSubject 的上限一致。
const maxDBInstanceID = 100

// dbDirectorySource 是 dbDirectory 需要的最小 etcd 能力；*etcdclient.Client 实现它。
// 抽成接口便于单测注入 fake，不依赖真实 etcd。
type dbDirectorySource interface {
	GetPrefix(ctx context.Context, prefix string) (map[string]string, error)
	Watch(ctx context.Context, key string, withPrefix bool, h etcdclient.WatchHandler) (func(), error)
}

var _ dbDirectorySource = (*etcdclient.Client)(nil)

type dbDirectory struct {
	log    *slog.Logger
	prefix string
	source dbDirectorySource

	mu          sync.Mutex
	started     bool
	stopped     bool
	initialized bool
	ids         map[int]struct{}
	pending     []etcdclient.Event
	stopWatch   func()
	reason      string

	snapshot atomic.Pointer[[]int]
}

func newDBDirectory(log *slog.Logger, cluster string, source dbDirectorySource) *dbDirectory {
	return &dbDirectory{
		log:    log,
		prefix: etcdclient.ServicePrefix(cluster, "db"),
		source: source,
		ids:    make(map[int]struct{}),
	}
}

// start 启动目录：先订阅 watch，再拉一次全量。返回 error 仅用于启动告警；
// 即使 list 失败，后续 watch 事件仍可逐步恢复目录。
func (d *dbDirectory) start(ctx context.Context) error {
	d.mu.Lock()
	if d.started {
		d.mu.Unlock()
		return nil
	}
	if d.source == nil {
		d.reason = "etcd 未注入"
		d.mu.Unlock()
		return fmt.Errorf("dbDirectory: etcd 未注入")
	}
	d.started = true
	d.stopped = false
	d.mu.Unlock()

	stop, err := d.source.Watch(context.Background(), d.prefix, true, d.onEvents)
	if err != nil {
		d.mu.Lock()
		d.reason = fmt.Sprintf("启动 etcd watch 失败: %v", err)
		d.stopped = true
		d.mu.Unlock()
		return fmt.Errorf("watch %s 失败: %w", d.prefix, err)
	}
	d.mu.Lock()
	if d.stopped {
		// start 与 stop 并发：立即撤销 watch。正常生命周期不会走到这里。
		d.mu.Unlock()
		stop()
		return nil
	}
	d.stopWatch = stop
	d.mu.Unlock()

	list, listErr := d.source.GetPrefix(ctx, d.prefix)

	d.mu.Lock()
	defer d.mu.Unlock()
	if d.stopped {
		return nil
	}
	d.ids = make(map[int]struct{})
	if listErr == nil {
		for key := range list {
			if id, ok := dbInstanceFromKey(d.prefix, key); ok {
				d.ids[id] = struct{}{}
			}
		}
	}
	for _, ev := range d.pending {
		d.applyEventLocked(ev)
	}
	d.pending = nil
	d.initialized = true
	d.publishLocked()

	if listErr != nil {
		d.reason = fmt.Sprintf("读取 etcd db 目录失败: %v", listErr)
		return fmt.Errorf("读取 %s 失败: %w", d.prefix, listErr)
	}
	if len(d.ids) == 0 {
		d.reason = "etcd 中无在线 db 注册"
	} else {
		d.reason = ""
		if d.log != nil {
			d.log.Info("db 目录已就绪", "prefix", d.prefix, "instances", len(d.ids))
		}
	}
	return nil
}

// onEvents 由 etcdclient.Watch 的独立 goroutine 调用。
func (d *dbDirectory) onEvents(events []etcdclient.Event) {
	d.mu.Lock()
	defer d.mu.Unlock()
	if d.stopped {
		return
	}
	if !d.initialized {
		d.pending = append(d.pending, events...)
		return
	}
	for _, ev := range events {
		d.applyEventLocked(ev)
	}
	d.publishLocked()
	if len(d.ids) == 0 {
		d.reason = "etcd 中无在线 db 注册"
	} else {
		d.reason = ""
	}
}

func (d *dbDirectory) applyEventLocked(ev etcdclient.Event) {
	id, ok := dbInstanceFromKey(d.prefix, ev.Key)
	if !ok {
		return
	}
	switch ev.Type {
	case "put":
		d.ids[id] = struct{}{}
	case "delete":
		delete(d.ids, id)
	}
}

func (d *dbDirectory) publishLocked() {
	if len(d.ids) == 0 {
		d.snapshot.Store(nil)
		return
	}
	sorted := make([]int, 0, len(d.ids))
	for id := range d.ids {
		sorted = append(sorted, id)
	}
	sort.Ints(sorted)
	d.snapshot.Store(&sorted)
}

// instances 返回当前在线 db 实例号（升序）。返回切片为共享只读快照，调用方不得修改。
func (d *dbDirectory) instances() []int {
	if d == nil {
		return nil
	}
	p := d.snapshot.Load()
	if p == nil {
		return nil
	}
	return *p
}

// stop 取消 watch 并清空快照，幂等；已在途请求继续使用它们已拿到的旧快照。
func (d *dbDirectory) stop() {
	if d == nil {
		return
	}
	d.mu.Lock()
	if d.stopped {
		d.mu.Unlock()
		return
	}
	d.stopped = true
	d.initialized = false
	d.ids = nil
	d.pending = nil
	d.reason = "db 目录已停止"
	stop := d.stopWatch
	d.stopWatch = nil
	d.snapshot.Store(nil)
	d.mu.Unlock()
	if stop != nil {
		stop()
	}
}

// fallbackReason 返回当前无可用目录的原因，用于回退告警。
func (d *dbDirectory) fallbackReason() string {
	if d == nil {
		return "etcd 未注入"
	}
	d.mu.Lock()
	defer d.mu.Unlock()
	if d.reason != "" {
		return d.reason
	}
	return "etcd db 目录为空"
}

// dbInstanceFromKey 从 /<cluster>/services/db/<instance> 提取实例号；
// 只接受规范十进制且 1..100 的键，忽略组键/异常键。
func dbInstanceFromKey(prefix, key string) (int, bool) {
	if !strings.HasPrefix(key, prefix) {
		return 0, false
	}
	suffix := strings.TrimPrefix(key, prefix)
	if suffix == "" || strings.Contains(suffix, "/") {
		return 0, false
	}
	id, err := strconv.Atoi(suffix)
	if err != nil || id <= 0 || id > maxDBInstanceID || strconv.Itoa(id) != suffix {
		return 0, false
	}
	return id, true
}
