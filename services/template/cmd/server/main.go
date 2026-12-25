// Command server 是 Go 服务模板的入口：
// 加载并校验配置 → 连接 NATS（自动重连）→ 注册命令/事件处理器 →
// 启动 HTTP 接入层 → 监听退出信号做优雅关闭。
//
// 复制本目录为 services/<新服务名> 后：
//  1. 修改 go.mod 的 module 路径与本文件的 import
//  2. 在 internal/protocol/subjects.go 登记 subject，在 internal/service 写业务
//  3. 修改 internal/httpapi 的路由与 internal/config 的默认值
package main

import (
	"context"
	"errors"
	"fmt"
	"log/slog"
	"net"
	"net/http"
	"os"
	"os/signal"
	"strings"
	"syscall"
	"time"

	"gbserver/services/template/internal/config"
	"gbserver/services/template/internal/httpapi"
	"gbserver/services/template/internal/natsclient"
	"gbserver/services/template/internal/protocol"
	"gbserver/services/template/internal/service"
)

func main() {
	if err := run(); err != nil {
		fmt.Fprintln(os.Stderr, "启动失败:", err)
		os.Exit(1)
	}
}

func run() error {
	cfg, err := config.Load()
	if err != nil {
		return fmt.Errorf("配置校验失败: %w", err)
	}
	log := newLogger(cfg)

	// 1. 连接 NATS。连接失败直接启动失败；运行期断线由客户端后台自动重连。
	nc, err := natsclient.Connect(cfg.NatsURL, cfg.ServiceName, log, natsclient.Options{
		RequestTimeout: cfg.RequestTimeout,
	})
	if err != nil {
		return err
	}
	defer nc.Close()

	// 2. 注册业务处理器。同一服务的多个实例共用队列组，NATS 侧做负载均衡。
	svc := service.New(log)
	if _, err := nc.Handle(protocol.SubjectCmdEcho, cfg.NatsQueueGroup,
		func(ctx context.Context, _ protocol.Meta, body []byte) ([]byte, error) {
			return svc.Echo(ctx, body)
		}); err != nil {
		return err
	}

	// 3. 启动 HTTP 服务。先 Listen 再 Serve，端口占用等错误能在启动阶段暴露。
	ln, err := net.Listen("tcp", cfg.HTTPAddr)
	if err != nil {
		return fmt.Errorf("监听 HTTP %s 失败: %w", cfg.HTTPAddr, err)
	}
	httpSrv := &http.Server{
		Handler:           httpapi.New(log, cfg.ServiceName, nc),
		ReadHeaderTimeout: 5 * time.Second,
		ReadTimeout:       15 * time.Second,
		WriteTimeout:      15 * time.Second,
		IdleTimeout:       60 * time.Second,
	}
	serveErr := make(chan error, 1)
	go func() {
		serveErr <- httpSrv.Serve(ln)
	}()
	log.Info("服务已启动",
		"http", ln.Addr().String(),
		"nats", cfg.NatsURL,
		"queue", cfg.NatsQueueGroup,
	)

	// 4. 等待退出信号或 HTTP 服务异常退出。
	sigCtx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()

	exitErr := error(nil)
	select {
	case <-sigCtx.Done():
		log.Info("收到退出信号，开始优雅关闭")
	case err := <-serveErr:
		if err != nil && !errors.Is(err, http.ErrServerClosed) {
			exitErr = fmt.Errorf("HTTP 服务异常退出: %w", err)
			log.Error("HTTP 服务异常退出", "err", err)
		}
	}

	// 5. 优雅关闭：HTTP 先停止接收新请求并等待在途请求，再排空 NATS 回调。
	shutdownCtx, cancel := context.WithTimeout(context.Background(), cfg.ShutdownTimeout)
	defer cancel()
	if err := httpSrv.Shutdown(shutdownCtx); err != nil {
		log.Warn("HTTP 优雅关闭超时，强制关闭", "err", err)
		_ = httpSrv.Close()
	}
	if err := nc.Drain(shutdownCtx); err != nil {
		log.Warn("NATS 排空未在超时内完成", "err", err)
	}
	log.Info("服务已退出")
	return exitErr
}

// newLogger 创建结构化 JSON 日志（stdout），级别由配置决定，非法值回退 info。
func newLogger(cfg config.Config) *slog.Logger {
	level := slog.LevelInfo
	switch strings.ToLower(cfg.LogLevel) {
	case "debug":
		level = slog.LevelDebug
	case "warn":
		level = slog.LevelWarn
	case "error":
		level = slog.LevelError
	}
	return slog.New(slog.NewJSONHandler(os.Stdout, &slog.HandlerOptions{Level: level})).
		With("service", cfg.ServiceName)
}
