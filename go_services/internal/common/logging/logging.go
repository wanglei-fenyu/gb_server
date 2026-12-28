// Package logging 提供 Go 服务统一的结构化日志，底层使用专门的日志库 zap
// （对齐 C++ 侧 spdlog）+ lumberjack 文件轮转。
//
// 对外仍暴露标准库 *slog.Logger 接口：业务模块、HTTP 中间件、NATS/etcd 客户端
// 全部按 log/slog 的结构化 key-value 方式打日志，无需感知 zap；日志的编码、
// 双写（控制台 + 文件）、轮转、异步刷盘与运行时改级别由本包集中处理。
//
// 配置项与 C++ 侧共用 resource/config/config.yml 的 log: 段（level/dir/console/
// async/max_size_mb/max_files），SVC_* 环境变量可覆盖；落盘规则与 C++ 完全一致：
// <dir>/<service>/<service><instance>_<YYYYMMDD_HHMMSS>.log，
// 由服务名、实例号与启动时间共同确定，一次启动一个文件。
// <dir> 可用进程环境变量 GB_LOG_ROOT 覆盖，便于把多套实例统一收拢到项目根 logs/。
package logging

import (
	"context"
	"errors"
	"fmt"
	"log/slog"
	"os"
	"path/filepath"
	"strings"
	"time"

	"go.uber.org/zap"
	"go.uber.org/zap/zapcore"
	"gopkg.in/natefinch/lumberjack.v2"
)

// Options 对应 config.yml 的 log: 段 + 进程身份信息。
type Options struct {
	// Level 日志级别：debug / info / warn / error。
	Level string
	// Dir 日志根目录；为空表示不写文件（只输出控制台）。
	Dir string
	// Service 服务名：既是日志里的 service 字段，也是子目录名和文件名前缀
	// （<dir>/<service>/<service><instance>_<时间戳>.log）。
	Service string
	// AppType / InstanceID 写入每条日志的固定字段，便于与 C++ 日志对齐检索。
	AppType    int
	InstanceID int
	// Console 是否同时输出到控制台。
	Console bool
	// Async 是否用 zap 的 BufferedWriteSyncer 异步刷盘。
	Async bool
	// MaxSizeMB 单个日志文件大小上限（MB），MaxFiles 轮转保留份数。
	MaxSizeMB int
	MaxFiles  int
	// StartTime 本次进程启动时间，决定日志文件名中的时间戳；为零值取 time.Now()。
	StartTime time.Time
}

// Controller 暴露运行时日志控制（对齐 C++ /admin/log/level）。
type Controller struct {
	level    zap.AtomicLevel
	zap      *zap.Logger
	file     *lumberjack.Logger
	buffered *zapcore.BufferedWriteSyncer
}

// ParseLevel 把 slog/config 风格的级别名解析为 zapcore.Level。
func ParseLevel(s string) (zapcore.Level, error) {
	var lvl zapcore.Level
	if err := lvl.UnmarshalText([]byte(strings.ToLower(strings.TrimSpace(s)))); err != nil {
		return zapcore.InfoLevel, fmt.Errorf("非法日志级别 %q（可选 debug/info/warn/error）", s)
	}
	return lvl, nil
}

// New 构造 *slog.Logger 与运行时控制器。至少一个输出（控制台或文件）始终可用。
func New(opts Options) (*slog.Logger, *Controller, error) {
	lvl, err := ParseLevel(opts.Level)
	if err != nil {
		return nil, nil, err
	}
	atomic := zap.NewAtomicLevelAt(lvl)

	encCfg := zap.NewProductionEncoderConfig()
	encCfg.TimeKey = "ts"
	encCfg.EncodeTime = zapcore.ISO8601TimeEncoder
	encCfg.EncodeLevel = zapcore.LowercaseLevelEncoder
	encCfg.EncodeDuration = zapcore.MillisDurationEncoder
	enc := zapcore.NewJSONEncoder(encCfg)

	writers := make([]zapcore.WriteSyncer, 0, 2)
	if opts.Console {
		writers = append(writers, zapcore.AddSync(os.Stdout))
	}
	var lj *lumberjack.Logger
	if dir := strings.TrimSpace(opts.Dir); dir != "" {
		sub := filepath.Join(dir, sanitize(opts.Service))
		if err := os.MkdirAll(sub, 0o755); err != nil {
			return nil, nil, fmt.Errorf("创建日志目录 %s 失败: %w", sub, err)
		}
		maxSize := opts.MaxSizeMB
		if maxSize <= 0 {
			maxSize = 100
		}
		stamp := opts.StartTime
		if stamp.IsZero() {
			stamp = startupTime()
		}
		lj = &lumberjack.Logger{
			Filename:   logFilePath(dir, opts.Service, opts.InstanceID, stamp),
			MaxSize:    maxSize,
			MaxBackups: opts.MaxFiles,
			LocalTime:  true,
		}
		writers = append(writers, zapcore.AddSync(lj))
	}
	if len(writers) == 0 {
		writers = append(writers, zapcore.AddSync(os.Stdout)) // 至少保留一个输出
	}

	var ws zapcore.WriteSyncer = zapcore.NewMultiWriteSyncer(writers...)
	var buffered *zapcore.BufferedWriteSyncer
	if opts.Async {
		buffered = &zapcore.BufferedWriteSyncer{
			WS:            ws,
			Size:          256 * 1024,
			FlushInterval: time.Second,
		}
		ws = buffered
	}

	// 固定身份字段放在 core 上（zapcore.Core.With）：无论后续 slog.WithGroup
	// 怎么嵌套，它们都保持顶层键，与 C++ 日志的固定字段风格一致。
	core := zapcore.NewCore(enc, ws, atomic).With([]zapcore.Field{
		zap.String("service", opts.Service),
		zap.Int("app_type", opts.AppType),
		zap.Int("instance", opts.InstanceID),
	})
	ctl := &Controller{level: atomic, zap: zap.New(core), file: lj, buffered: buffered}
	return slog.New(&zapHandler{core: core}), ctl, nil
}

// Level 返回当前级别名。
func (c *Controller) Level() string { return c.level.Level().String() }

// ZapLogger 返回底层 zap logger，供同样使用 zap 的第三方库（如 etcd clientv3）
// 复用同一套编码、级别与输出，避免它们自己写 stderr。
func (c *Controller) ZapLogger() *zap.Logger { return c.zap }

// SetLevel 运行时改级别（供 /admin/log/level 调用），非法级别返回错误且不改动。
func (c *Controller) SetLevel(s string) error {
	lvl, err := ParseLevel(s)
	if err != nil {
		return err
	}
	c.level.SetLevel(lvl)
	return nil
}

// Flush 把缓冲中的日志刷到磁盘。
func (c *Controller) Flush() error {
	if c.buffered != nil {
		return c.buffered.Sync()
	}
	return nil
}

// Close 停止异步刷盘协程并关闭轮转文件；服务退出时调用。
func (c *Controller) Close() error {
	var errs []error
	if c.buffered != nil {
		if err := c.buffered.Stop(); err != nil {
			errs = append(errs, err)
		}
	}
	if c.file != nil {
		if err := c.file.Close(); err != nil {
			errs = append(errs, err)
		}
	}
	return errors.Join(errs...)
}

// startupTime 返回本次启动时间：编排脚本可用 GB_LOG_STAMP 注入统一时间戳
// （格式 YYYYMMDD_HHMMSS），非法值退回 time.Now()。与 C++ MakeLogStamp 一致。
func startupTime() time.Time {
	if v := os.Getenv("GB_LOG_STAMP"); v != "" {
		if t, err := time.ParseInLocation("20060102_150405", v, time.Local); err == nil {
			return t
		}
	}
	return time.Now()
}

// logFilePath 生成统一日志路径：<dir>/<service>/<service><instance>_<stamp>.log。
// 与 C++ gb::logcfg::BuildLogFilePath 规则一致（服务名、实例号、启动时间戳）。
func logFilePath(dir, service string, instance int, stamp time.Time) string {
	s := sanitize(service)
	return filepath.Join(dir, s, fmt.Sprintf("%s%d_%s.log", s, instance, stamp.Format("20060102_150405")))
}

// sanitize 把服务名限制为文件名安全字符，避免 log.dir 被路径穿越利用。
func sanitize(name string) string {
	name = strings.TrimSpace(name)
	if name == "" {
		return "service"
	}
	var b strings.Builder
	for _, r := range name {
		if (r >= 'a' && r <= 'z') || (r >= 'A' && r <= 'Z') || (r >= '0' && r <= '9') || r == '-' || r == '_' {
			b.WriteRune(r)
		} else {
			b.WriteByte('_')
		}
	}
	return b.String()
}

// zapHandler 把 log/slog 的记录桥接到 zapcore.Core。
// WithGroup 以 "group.key" 扁平前缀表达（zap 原生无嵌套字段），与 C++ 结构化字段风格一致。
type zapHandler struct {
	core   zapcore.Core
	attrs  []slog.Attr
	prefix string
}

func (h *zapHandler) Enabled(_ context.Context, level slog.Level) bool {
	return h.core.Enabled(toZapLevel(level))
}

func (h *zapHandler) Handle(_ context.Context, r slog.Record) error {
	ent := zapcore.Entry{
		Level:      toZapLevel(r.Level),
		Time:       r.Time,
		Message:    r.Message,
		LoggerName: "gb_go",
	}
	if ent.Time.IsZero() {
		ent.Time = time.Now()
	}
	fields := make([]zapcore.Field, 0, len(h.attrs)+r.NumAttrs())
	fields = appendAttrs(fields, h.prefix, h.attrs)
	r.Attrs(func(a slog.Attr) bool {
		fields = appendAttrs(fields, h.prefix, []slog.Attr{a})
		return true
	})
	if ce := h.core.Check(ent, nil); ce != nil {
		ce.Write(fields...)
	}
	return nil
}

func (h *zapHandler) WithAttrs(attrs []slog.Attr) slog.Handler {
	next := *h
	next.attrs = append(append([]slog.Attr(nil), h.attrs...), attrs...)
	return &next
}

func (h *zapHandler) WithGroup(name string) slog.Handler {
	if name == "" {
		return h
	}
	next := *h
	next.prefix = h.prefix + name + "."
	return &next
}

func toZapLevel(l slog.Level) zapcore.Level {
	switch {
	case l < slog.LevelInfo:
		return zapcore.DebugLevel
	case l < slog.LevelWarn:
		return zapcore.InfoLevel
	case l < slog.LevelError:
		return zapcore.WarnLevel
	default:
		return zapcore.ErrorLevel
	}
}

func appendAttrs(dst []zapcore.Field, prefix string, attrs []slog.Attr) []zapcore.Field {
	for _, a := range attrs {
		if a.Key == "" {
			continue
		}
		name := prefix + a.Key
		v := a.Value.Resolve()
		if v.Kind() == slog.KindGroup {
			dst = appendAttrs(dst, name+".", v.Group())
			continue
		}
		dst = append(dst, zap.Any(name, v.Any()))
	}
	return dst
}
