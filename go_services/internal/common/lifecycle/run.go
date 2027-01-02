// Package lifecycle 提供所有 Go 服务统一的启动入口与生命周期：
// 解析 -t/-i/-e/-r → 加载配置 → 连 NATS → 初始化业务模块 → 监听 HTTP → 优雅退出。
package lifecycle

import (
	"context"
	"errors"
	"flag"
	"fmt"
	"net"
	"net/http"
	"os"
	"os/signal"
	"path/filepath"
	"strconv"
	"strings"
	"syscall"
	"time"

	"gbserver/go_services/internal/common/config"
	"gbserver/go_services/internal/common/etcdclient"
	"gbserver/go_services/internal/common/httpapi"
	"gbserver/go_services/internal/common/logging"
	"gbserver/go_services/internal/common/metrics"
	"gbserver/go_services/internal/common/module"
	"gbserver/go_services/internal/common/natsclient"
)

// Run 启动一个 Go 服务。appType 是该可执行文件对应的 APP_TYPE 枚举值，
// 与 C++ 侧 -t 参数语义完全一致；factory 提供业务模块。
func Run(appType int, factory module.Factory) error {
	if factory == nil {
		return errors.New("lifecycle: 模块工厂不能为 nil")
	}

	var (
		typeFlag = flag.Int("t", appType, "process type (APP_TYPE: 1=db, 2=game, 3=scene, 4=gateway, 5=login, 6=mail, 7=chat)")
		instFlag = flag.Int("i", 1, "instance id (1..100)")
		envFlag  = flag.String("e", "", "path to the .env file")
		resFlag  = flag.String("r", "", "resource path (contains config/config.yml)")
	)
	flag.Parse()

	if *typeFlag != appType {
		return fmt.Errorf("-t=%d 与可执行文件编译的服务类型 APP_TYPE=%d 不一致", *typeFlag, appType)
	}
	if *instFlag < 1 || *instFlag > 100 {
		return fmt.Errorf("无效的 -i/--instance 值 %d（应为 1..100）", *instFlag)
	}
	if *envFlag != "" {
		if err := os.Setenv("GB_ENV_FILE", *envFlag); err != nil {
			return err
		}
	}
	if *resFlag != "" && os.Getenv("GB_CONFIG_FILE") == "" {
		if err := os.Setenv("GB_CONFIG_FILE", filepath.Join(*resFlag, "config", "config.yml")); err != nil {
			return err
		}
	}
	if err := os.Setenv("GB_INSTANCE_ID", strconv.Itoa(*instFlag)); err != nil {
		return err
	}

	mod := factory()
	cfg, err := config.Load(appType, mod.Name())
	if err != nil {
		return fmt.Errorf("配置校验失败: %w", err)
	}
	log, logCtl, err := logging.New(logging.Options{
		Level:      cfg.LogLevel,
		Dir:        cfg.LogDir,
		Service:    cfg.ServiceName,
		AppType:    cfg.AppType,
		InstanceID: cfg.ServiceID,
		Console:    cfg.LogConsole,
		Async:      cfg.LogAsync,
		MaxSizeMB:  cfg.LogMaxSizeMB,
		MaxFiles:   cfg.LogMaxFiles,
	})
	if err != nil {
		return fmt.Errorf("初始化日志失败: %w", err)
	}
	defer logCtl.Close()

	// 0. Prometheus 指标注册表（gb_go_*），供 HTTP 中间件、NATS、etcd 埋点。
	m := metrics.New(cfg.ServiceName, cfg.AppType, cfg.ServiceID, "dev")

	// 1. 连接 NATS。连接失败直接退出；运行期断线由客户端后台自动重连。
	nc, err := natsclient.Connect(cfg.NatsURL, cfg.ServiceName, log, natsclient.Options{
		RequestTimeout: cfg.RequestTimeout,
		Metrics:        m,
		Cluster:        cfg.Cluster,
	})
	if err != nil {
		return err
	}
	defer nc.Close()

	// 1.5 可选 etcd：连接失败只告警不阻断启动（与 C++ EtcdManager 一致），
	//     连接成功则把本实例的 HTTP 地址注册到 /<cluster>/services/<name>/<instance>。
	var (
		etcd       *etcdclient.Client
		unregister func()
	)
	if ends := etcdclient.NormalizeEndpoints(cfg.EtcdURL); len(ends) > 0 {
		ec, err := etcdclient.Connect(context.Background(), etcdclient.Options{
			Endpoints:   ends,
			DialTimeout: cfg.RequestTimeout,
			Log:         log,
			ZapLogger:   logCtl.ZapLogger(),
			Metrics:     m,
			Cluster:     cfg.Cluster,
		})
		if err != nil {
			log.Warn("etcd 连接失败，服务继续启动（etcd 为可选中间件）", "err", err)
		} else {
			etcd = ec
			defer etcd.Close()
			// etcd 注册用对外宣告地址（bind_ip 可能是 0.0.0.0，不可用于被连接），
			// 值结构与 C++ GbServiceInstance 完全一致（lifecycle 只负责组装）。
			host := cfg.AdvertiseIP
			if host == "" || host == "0.0.0.0" || host == "::" {
				host = "127.0.0.1"
			}
			// 地址统一为 host:port（不带 scheme），与 C++ tcp_addr/admin_addr 一致。
			addr := cfg.HTTPAddr
			if strings.HasPrefix(addr, ":") {
				addr = host + addr
			}
			inst := etcdclient.ServiceInstance{
				Service:   cfg.ServiceName,
				AppType:   cfg.AppType,
				Instance:  cfg.ServiceID,
				Group:     cfg.Group,
				HTTPAddr:  addr,
				AdminAddr: addr, // Go 无独立 admin 端口，管理端点挂在 go_http 上
			}
			stop, err := etcd.RegisterInstance(context.Background(), inst, 10)
			if err != nil {
				log.Warn("etcd 服务注册失败", "err", err)
			} else {
				unregister = stop
			}
		}
	}

	// 2. 公共 HTTP 入口（探针 + 中间件），挂 /metrics 与 /admin/log/level，
	//    再交给业务模块注册自己的路由与 NATS 处理器。
	api := httpapi.New(log, cfg.ServiceName, nc)
	api.Configure(m, logCtl, cfg.AdminToken)
	api.Mux().Handle("GET /metrics", m.Handler(cfg.AdminToken))
	if err := mod.Init(module.Deps{
		Log:    log,
		Config: cfg,
		Nats:   nc,
		Etcd:   etcd,
		HTTP:   api,
	}); err != nil {
		return fmt.Errorf("初始化模块 %s 失败: %w", mod.Name(), err)
	}

	// 3. 先 Listen 再 Serve，端口占用等错误能在启动阶段暴露。
	ln, err := net.Listen("tcp", cfg.HTTPAddr)
	if err != nil {
		return fmt.Errorf("监听 HTTP %s 失败: %w", cfg.HTTPAddr, err)
	}
	httpSrv := &http.Server{
		Handler:           api.Handler(),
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
		"app_type", cfg.AppType,
		"service", cfg.ServiceName,
		"instance", cfg.ServiceID,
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
	if s, ok := mod.(module.Shutdowner); ok {
		s.Shutdown()
	}
	if unregister != nil {
		unregister()
	}
	if err := nc.Drain(shutdownCtx); err != nil {
		log.Warn("NATS 排空未在超时内完成", "err", err)
	}
	log.Info("服务已退出")
	return exitErr
}
