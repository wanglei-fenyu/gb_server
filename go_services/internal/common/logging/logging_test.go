package logging

import (
	"bufio"
	"encoding/json"
	"log/slog"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

var testStamp = time.Date(2026, 12, 26, 17, 30, 0, 0, time.Local)

func testLogFile(dir string) string {
	return logFilePath(dir, "mail", 1, testStamp)
}

func testOptions(dir string) Options {
	return Options{
		Level:      "debug",
		Dir:        dir,
		Service:    "mail",
		AppType:    6,
		InstanceID: 1,
		Console:    false, // 单测只写文件，避免污染 stdout
		MaxSizeMB:  1,
		MaxFiles:   2,
		StartTime:  testStamp,
	}
}

func readLines(t *testing.T, path string) []map[string]any {
	t.Helper()
	f, err := os.Open(path)
	if err != nil {
		t.Fatalf("打开日志失败: %v", err)
	}
	defer f.Close()
	var out []map[string]any
	s := bufio.NewScanner(f)
	for s.Scan() {
		var m map[string]any
		if err := json.Unmarshal(s.Bytes(), &m); err != nil {
			t.Fatalf("日志不是合法 JSON: %v, line=%s", err, s.Text())
		}
		out = append(out, m)
	}
	if err := s.Err(); err != nil {
		t.Fatalf("读日志失败: %v", err)
	}
	return out
}

func TestNewWritesStructuredJSON(t *testing.T) {
	dir := t.TempDir()
	log, ctl, err := New(testOptions(dir))
	if err != nil {
		t.Fatalf("New: %v", err)
	}
	defer ctl.Close()

	log.Info("服务已启动", "http", ":18600", "ok", true)
	log.With("component", "http").Warn("慢请求", "duration_ms", 120)
	log.WithGroup("nats").Info("已连接", "url", "nats://127.0.0.1:4222")
	if err := ctl.Flush(); err != nil {
		t.Fatalf("Flush: %v", err)
	}

	lines := readLines(t, testLogFile(dir))
	if len(lines) != 3 {
		t.Fatalf("日志条数 = %d, want 3: %+v", len(lines), lines)
	}
	for _, l := range lines {
		if l["service"] != "mail" || l["app_type"] != float64(6) || l["instance"] != float64(1) {
			t.Errorf("缺少固定身份字段: %+v", l)
		}
		if l["level"] == nil || l["msg"] == nil || l["ts"] == nil {
			t.Errorf("缺少 zap 标准字段: %+v", l)
		}
	}
	if lines[0]["http"] != ":18600" || lines[0]["ok"] != true || lines[0]["level"] != "info" {
		t.Errorf("首条日志字段异常: %+v", lines[0])
	}
	if lines[1]["component"] != "http" || lines[1]["duration_ms"] != float64(120) || lines[1]["level"] != "warn" {
		t.Errorf("With 派生字段异常: %+v", lines[1])
	}
	if lines[2]["nats.url"] != "nats://127.0.0.1:4222" {
		t.Errorf("WithGroup 扁平前缀异常: %+v", lines[2])
	}
}

func TestSetLevelFiltersAndRestores(t *testing.T) {
	dir := t.TempDir()
	opts := testOptions(dir)
	opts.Level = "info"
	log, ctl, err := New(opts)
	if err != nil {
		t.Fatalf("New: %v", err)
	}
	defer ctl.Close()

	log.Debug("被过滤")
	if ctl.Level() != "info" {
		t.Errorf("Level() = %q, want info", ctl.Level())
	}
	if err := ctl.SetLevel("debug"); err != nil {
		t.Fatalf("SetLevel(debug): %v", err)
	}
	log.Debug("已开启")
	log.Info("信息")
	if err := ctl.SetLevel("error"); err != nil {
		t.Fatalf("SetLevel(error): %v", err)
	}
	log.Info("再次被过滤")
	if err := ctl.SetLevel("bogus"); err == nil {
		t.Error("非法级别应返回错误")
	}
	if ctl.Level() != "error" {
		t.Errorf("非法级别不应改动当前级别, got %q", ctl.Level())
	}
	if err := ctl.Flush(); err != nil {
		t.Fatalf("Flush: %v", err)
	}

	lines := readLines(t, testLogFile(dir))
	if len(lines) != 2 {
		t.Fatalf("应只保留 2 条 (debug + info), got %d: %+v", len(lines), lines)
	}
	if lines[0]["msg"] != "已开启" || lines[1]["msg"] != "信息" {
		t.Errorf("级别过滤结果异常: %+v", lines)
	}
}

func TestLogFilePathLayout(t *testing.T) {
	// 与 C++ gb::logcfg::BuildLogFilePath 完全同构：<dir>/<service>/<service><实例号>_<时间戳>.log
	want := filepath.Join("logs", "game", "game2_20261226_173000.log")
	if got := logFilePath("logs", "game", 2, testStamp); got != want {
		t.Errorf("日志路径 = %q, want %q", got, want)
	}
	wantSafe := filepath.Join("logs", "___evil", "___evil1_20261226_173000.log")
	if got := logFilePath("logs", "../evil", 1, testStamp); got != wantSafe {
		t.Errorf("服务名消毒后路径 = %q, want %q", got, wantSafe)
	}
}

func TestParseLevelAndSanitize(t *testing.T) {
	for _, name := range []string{"debug", "INFO", "warn", "error"} {
		if _, err := ParseLevel(name); err != nil {
			t.Errorf("ParseLevel(%q): %v", name, err)
		}
	}
	if _, err := ParseLevel("verbose"); err == nil {
		t.Error("非法级别应报错")
	}
	if got := sanitize("../evil/name"); got != "___evil_name" {
		t.Errorf("sanitize 未消除路径穿越: %q", got)
	}
	if got := sanitize(""); got != "service" {
		t.Errorf("空服务名兜底异常: %q", got)
	}
}

func TestAsyncFlushAndClose(t *testing.T) {
	dir := t.TempDir()
	opts := testOptions(dir)
	opts.Async = true
	log, ctl, err := New(opts)
	if err != nil {
		t.Fatalf("New: %v", err)
	}
	log.Error("异步日志", "err", "boom")
	if err := ctl.Flush(); err != nil {
		t.Fatalf("Flush: %v", err)
	}
	if err := ctl.Close(); err != nil {
		t.Fatalf("Close: %v", err)
	}
	lines := readLines(t, testLogFile(dir))
	if len(lines) != 1 || !strings.Contains(lines[0]["msg"].(string), "异步日志") {
		t.Fatalf("异步刷盘失败: %+v", lines)
	}
}

func TestSlogInterfaceCompat(t *testing.T) {
	// 公共层保持 *slog.Logger 接口，业务代码无需改动即可使用本包。
	dir := t.TempDir()
	log, ctl, err := New(testOptions(dir))
	if err != nil {
		t.Fatalf("New: %v", err)
	}
	defer ctl.Close()
	var _ *slog.Logger = log
	log.LogAttrs(nil, slog.LevelInfo, "attrs", slog.String("k", "v"))
	if err := ctl.Flush(); err != nil {
		t.Fatal(err)
	}
	lines := readLines(t, testLogFile(dir))
	if len(lines) != 1 || lines[0]["k"] != "v" {
		t.Fatalf("LogAttrs 异常: %+v", lines)
	}
}
