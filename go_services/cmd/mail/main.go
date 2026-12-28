// Command mail-server 是邮件服务（APP_MAIL=5）的薄入口。
// 与 C++ 服务一致：-t <APP_TYPE> -i <实例号> -e <.env> -r <resource>。
package main

import (
	"fmt"
	"os"

	"gbserver/go_services/internal/common/appconst"
	"gbserver/go_services/internal/common/lifecycle"
	"gbserver/go_services/internal/modules/mail"
)

func main() {
	if err := lifecycle.Run(appconst.AppMail, mail.New); err != nil {
		fmt.Fprintln(os.Stderr, "启动失败:", err)
		os.Exit(1)
	}
}
