// cmd/login — Go 登录服务薄入口（APP_LOGIN=5）。
// 面向客户端提供 POST /api/login，校验用户名/密码并返回网关连接地址。
package main

import (
	"fmt"
	"os"

	"gbserver/go_services/internal/common/appconst"
	"gbserver/go_services/internal/common/lifecycle"
	"gbserver/go_services/internal/modules/login"
)

func main() {
	if err := lifecycle.Run(appconst.AppLogin, login.New); err != nil {
		fmt.Fprintln(os.Stderr, "启动失败:", err)
		os.Exit(1)
	}
}
