// db_directory_test.go — db 目录（etcd list + watch 快照）与回退告警的纯逻辑单测。
package login

import (
	"context"
	"errors"
	"log/slog"
	"reflect"
	"strings"
	"sync"
	"testing"
	"time"

	"gbserver/go_services/internal/common/etcdclient"
)

type fakeEtcdSource struct {
	mu          sync.Mutex
	keys        map[string]string
	listErr     error
	watchErr    error
	listPrefix  string
	watchPrefix string
	withPrefix  bool
	handler     etcdclient.WatchHandler
	stopCalled  bool
	onList      func()
}

func newFakeEtcdSource(keys ...string) *fakeEtcdSource {
	f := &fakeEtcdSource{keys: make(map[string]string, len(keys))}
	for _, k := range keys {
		f.keys[k] = `{"service":"db"}`
	}
	return f
}

func (f *fakeEtcdSource) GetPrefix(_ context.Context, prefix string) (map[string]string, error) {
	f.mu.Lock()
	f.listPrefix = prefix
	listErr := f.listErr
	cb := f.onList
	out := make(map[string]string, len(f.keys))
	for k, v := range f.keys {
		out[k] = v
	}
	f.mu.Unlock()
	if cb != nil {
		cb()
	}
	if listErr != nil {
		return nil, listErr
	}
	return out, nil
}

func (f *fakeEtcdSource) Watch(_ context.Context, key string, withPrefix bool, h etcdclient.WatchHandler) (func(), error) {
	f.mu.Lock()
	defer f.mu.Unlock()
	f.watchPrefix = key
	f.withPrefix = withPrefix
	f.handler = h
	if f.watchErr != nil {
		return nil, f.watchErr
	}
	return func() {
		f.mu.Lock()
		f.stopCalled = true
		f.mu.Unlock()
	}, nil
}

func (f *fakeEtcdSource) emit(events ...etcdclient.Event) {
	f.mu.Lock()
	h := f.handler
	f.mu.Unlock()
	if h != nil {
		h(events)
	}
}

func (f *fakeEtcdSource) watchStopped() bool {
	f.mu.Lock()
	defer f.mu.Unlock()
	return f.stopCalled
}

func newBufferedLogger() (*slog.Logger, *syncBuffer) {
	buf := &syncBuffer{}
	return slog.New(slog.NewTextHandler(buf, nil)), buf
}

type syncBuffer struct {
	mu  sync.Mutex
	buf strings.Builder
}

func (b *syncBuffer) Write(p []byte) (int, error) {
	b.mu.Lock()
	defer b.mu.Unlock()
	return b.buf.Write(p)
}

func (b *syncBuffer) String() string {
	b.mu.Lock()
	defer b.mu.Unlock()
	return b.buf.String()
}

func TestDBDirectoryStartListAndWatch(t *testing.T) {
	src := newFakeEtcdSource(
		"/win_dev/services/db/1",
		"/win_dev/services/db/3",
		"/win_dev/services/db/0",     // 非法实例号
		"/win_dev/services/db/101",   // 超过上限
		"/win_dev/services/db/abc",   // 非数字
		"/win_dev/services/db/2/sub", // 多余层级
		"/win_dev/services/game/1",   // 非 db
		"/win_dev/groups/1/db/1",     // 组键不参与服务主键目录
	)
	dir := newDBDirectory(testLogger(), "win_dev", src)
	if err := dir.start(context.Background()); err != nil {
		t.Fatalf("start: %v", err)
	}
	if src.watchPrefix != "/win_dev/services/db/" || !src.withPrefix {
		t.Fatalf("watch 参数错误: prefix=%q withPrefix=%v", src.watchPrefix, src.withPrefix)
	}
	if src.listPrefix != "/win_dev/services/db/" {
		t.Fatalf("list 前缀 = %q", src.listPrefix)
	}
	if got, want := dir.instances(), []int{1, 3}; !reflect.DeepEqual(got, want) {
		t.Fatalf("初始快照 = %v, want %v", got, want)
	}

	// watch 增量：新增 / 下线；快照保持升序。
	src.emit(
		etcdclient.Event{Type: "put", Key: "/win_dev/services/db/2"},
		etcdclient.Event{Type: "delete", Key: "/win_dev/services/db/1"},
	)
	if got, want := dir.instances(), []int{2, 3}; !reflect.DeepEqual(got, want) {
		t.Fatalf("增量后快照 = %v, want %v", got, want)
	}

	// 目录清空时快照为空，回退原因可读。
	src.emit(
		etcdclient.Event{Type: "delete", Key: "/win_dev/services/db/2"},
		etcdclient.Event{Type: "delete", Key: "/win_dev/services/db/3"},
	)
	if got := dir.instances(); len(got) != 0 {
		t.Fatalf("清空后快照 = %v, want empty", got)
	}
	if reason := dir.fallbackReason(); !strings.Contains(reason, "无在线 db") {
		t.Errorf("fallbackReason = %q", reason)
	}

	// stop：幂等、清空快照、取消 watch。
	dir.stop()
	dir.stop()
	if got := dir.instances(); len(got) != 0 {
		t.Fatalf("stop 后快照 = %v, want empty", got)
	}
	if !src.watchStopped() {
		t.Error("stop 应调用 Watch 返回的停止函数")
	}
	// stop 后的晚到事件不得再改变目录。
	src.emit(etcdclient.Event{Type: "put", Key: "/win_dev/services/db/4"})
	if got := dir.instances(); len(got) != 0 {
		t.Fatalf("stop 后事件不应生效，快照 = %v", got)
	}
}

// list 尚未返回时到达的 watch 事件先缓存，待全量落地后回放，不能丢。
func TestDBDirectoryReplaysEventsDuringInitialList(t *testing.T) {
	src := newFakeEtcdSource(
		"/win_dev/services/db/1",
		"/win_dev/services/db/2",
	)
	src.onList = func() {
		src.emit(
			etcdclient.Event{Type: "delete", Key: "/win_dev/services/db/2"},
			etcdclient.Event{Type: "put", Key: "/win_dev/services/db/5"},
		)
	}
	dir := newDBDirectory(testLogger(), "win_dev", src)
	if err := dir.start(context.Background()); err != nil {
		t.Fatalf("start: %v", err)
	}
	if got, want := dir.instances(), []int{1, 5}; !reflect.DeepEqual(got, want) {
		t.Fatalf("快照 = %v, want %v", got, want)
	}
}

func TestDBDirectoryListErrorFallsBackThenRecoversByWatch(t *testing.T) {
	src := newFakeEtcdSource()
	src.listErr = errors.New("etcd unavailable")
	dir := newDBDirectory(testLogger(), "win_dev", src)
	if err := dir.start(context.Background()); err == nil {
		t.Fatal("list 失败时 start 应返回错误供启动告警")
	}
	if got := dir.instances(); len(got) != 0 {
		t.Fatalf("list 失败后快照 = %v, want empty", got)
	}
	if reason := dir.fallbackReason(); !strings.Contains(reason, "读取 etcd db 目录失败") {
		t.Errorf("fallbackReason = %q", reason)
	}
	// list 失败但 watch 仍活着：后续注册事件恢复目录。
	src.emit(etcdclient.Event{Type: "put", Key: "/win_dev/services/db/2"})
	if got, want := dir.instances(), []int{2}; !reflect.DeepEqual(got, want) {
		t.Fatalf("watch 事件后快照 = %v, want %v", got, want)
	}
	dir.stop()
}

func TestDBDirectoryWatchErrorReturnsError(t *testing.T) {
	src := newFakeEtcdSource("/win_dev/services/db/1")
	src.watchErr = errors.New("watch denied")
	dir := newDBDirectory(testLogger(), "win_dev", src)
	if err := dir.start(context.Background()); err == nil || !strings.Contains(err.Error(), "watch") {
		t.Fatalf("watch 失败应返回错误，得到 %v", err)
	}
	if got := dir.instances(); len(got) != 0 {
		t.Fatalf("watch 失败后快照 = %v, want empty", got)
	}
	if reason := dir.fallbackReason(); !strings.Contains(reason, "watch") {
		t.Errorf("fallbackReason = %q", reason)
	}
}

func TestDBInstanceFromKey(t *testing.T) {
	const prefix = "/win_dev/services/db/"
	cases := []struct {
		key  string
		want int
		ok   bool
	}{
		{"/win_dev/services/db/1", 1, true},
		{"/win_dev/services/db/100", 100, true},
		{"/win_dev/services/db/101", 0, false},
		{"/win_dev/services/db/0", 0, false},
		{"/win_dev/services/db/01", 0, false},
		{"/win_dev/services/db/-1", 0, false},
		{"/win_dev/services/db/abc", 0, false},
		{"/win_dev/services/db/", 0, false},
		{"/win_dev/services/db/1/2", 0, false},
		{"/win_dev/services/game/1", 0, false},
	}
	for _, tc := range cases {
		id, ok := dbInstanceFromKey(prefix, tc.key)
		if id != tc.want || ok != tc.ok {
			t.Errorf("dbInstanceFromKey(%q) = (%d,%v), want (%d,%v)", tc.key, id, ok, tc.want, tc.ok)
		}
	}
}

func TestRouteSubjectsFallbackWithoutEtcdWarnsOnce(t *testing.T) {
	cases := []struct {
		name string
		dir  *dbDirectory
		want string
	}{
		{"etcd 未注入", nil, "etcd 未注入"},
		{"etcd 目录为空", newStaticDBDirectory(), "etcd db 目录为空"},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			log, buf := newBufferedLogger()
			m := &Module{log: log, calls: &fakeCaller{}, timeout: time.Second, dbDir: tc.dir}
			got := m.routeSubjects(1001)
			if !reflect.DeepEqual(got, []string{"db.req"}) {
				t.Fatalf("routeSubjects = %v, want [db.req]", got)
			}
			// 多次调用只告警一次。
			_ = m.routeSubjects(1002)
			_ = m.routeSubjects(1003)
			logs := buf.String()
			if n := strings.Count(logs, "回退到 db.req 队列组"); n != 1 {
				t.Fatalf("回退告警次数 = %d, want 1; logs=%s", n, logs)
			}
			if !strings.Contains(logs, tc.want) {
				t.Errorf("告警应包含原因 %q，实际日志: %s", tc.want, logs)
			}
		})
	}
}

func TestModuleShutdownStopsDirectoryWatch(t *testing.T) {
	src := newFakeEtcdSource("/win_dev/services/db/1")
	dir := newDBDirectory(testLogger(), "win_dev", src)
	if err := dir.start(context.Background()); err != nil {
		t.Fatalf("start: %v", err)
	}
	m := &Module{log: testLogger(), calls: &fakeCaller{}, timeout: time.Second, dbDir: dir}
	m.Shutdown()
	m.Shutdown() // 幂等
	if !src.watchStopped() {
		t.Fatal("Module.Shutdown 应停止 db 目录 watch")
	}
	if got := m.routeSubjects(1); !reflect.DeepEqual(got, []string{"db.req"}) {
		t.Fatalf("stop 后 routeSubjects = %v, want fallback [db.req]", got)
	}
}

// newStaticDBDirectory 构造只含给定实例号的目录快照（不启动 etcd watch），
// 供路由/超时测试直接注入 Module。
func newStaticDBDirectory(instances ...int) *dbDirectory {
	d := &dbDirectory{ids: make(map[int]struct{}, len(instances))}
	for _, id := range instances {
		d.ids[id] = struct{}{}
	}
	d.publishLocked()
	return d
}
