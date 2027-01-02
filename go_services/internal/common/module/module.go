// Package module 定义 Go 服务的业务模块接口。
// 公共层负责配置、NATS 连接、HTTP 探针与优雅退出；业务模块只负责装配自己的
// NATS subject 处理器与 HTTP 路由，不重复实现启动流程。
package module

import (
	"log/slog"

	"gbserver/go_services/internal/common/config"
	"gbserver/go_services/internal/common/etcdclient"
	"gbserver/go_services/internal/common/httpapi"
	"gbserver/go_services/internal/common/natsclient"
)

// Deps 是模块初始化时注入的公共依赖。
// Etcd 可能为 nil（未配置 GB_ETCD_URL 或连接失败，etcd 属可选中间件），
// 模块使用前必须判空。
type Deps struct {
	Log    *slog.Logger
	Config config.Config
	Nats   *natsclient.Client
	Etcd   *etcdclient.Client
	HTTP   *httpapi.Server
}

// Module 是单个业务服务的装配单元。Name() 用于日志、NATS 客户端名与队列组兜底；
// Init 在 NATS 已连接、HTTP 公共路由已就绪后调用，注册业务处理器与路由。
type Module interface {
	Name() string
	Init(deps Deps) error
}

// Shutdowner 是可选的生命周期钩子：模块持有后台 goroutine / watch 等资源时实现它。
// lifecycle 在 HTTP 停服后、NATS 排空与 etcd 关闭之前调用；实现必须幂等且尽快返回。
type Shutdowner interface {
	Shutdown()
}

// Factory 创建模块实例，由各 cmd/<service>/main.go 传入 lifecycle.Run。
type Factory func() Module
