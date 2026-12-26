// cmd/robot — 全链路自测机器人（与普通 Go 服务同构：cmd/<name>/main.go +
// internal/modules/<name>，复用 common 的 msgids / protocol / tcpframe / logging）。
//
// 差异：它是主动发起请求的客户端，不监听 HTTP、不注册 etcd，跑完一遍
// 注册 → 登录 → 连 gate → ping/pong → 客户端消息 → echo 就退出，
// 成功打印 PASS 并返回 0，失败打印 FAIL 并返回 1，适合 CI / 本地一键自测。
package main

import (
	"context"
	"flag"
	"fmt"
	"log/slog"
	"os"
	"strings"
	"time"

	"gbserver/go_services/internal/modules/robot"
)

func main() {
	var (
		loginURL = flag.String("login", "http://127.0.0.1:18500", "login 服务 HTTP 地址")
		username = flag.String("u", "robot", "自测账号用户名")
		password = flag.String("p", "robot_pass", "自测账号密码")
		count    = flag.Int("n", 3, "发送并校验的业务消息条数")
		payload  = flag.String("payload", "hello from robot", "消息前缀")
		timeout  = flag.Duration("timeout", 5*time.Second, "单次网络操作超时")
	)
	flag.Parse()

	if *count < 0 || *count > 100 {
		fmt.Fprintln(os.Stderr, "-n 应在 0..100")
		os.Exit(2)
	}
	messages := make([]string, 0, *count)
	for i := 0; i < *count; i++ {
		messages = append(messages, fmt.Sprintf("%s #%d", *payload, i+1))
	}

	log := slog.New(slog.NewTextHandler(os.Stdout, &slog.HandlerOptions{Level: slog.LevelInfo}))
	ctx, cancel := context.WithTimeout(context.Background(), *timeout*time.Duration(*count+5))
	defer cancel()

	res, err := robot.Run(ctx, robot.Options{
		LoginBaseURL: *loginURL,
		Username:     *username,
		Password:     *password,
		Messages:     messages,
		Timeout:      *timeout,
		Log:          log,
	})
	if err != nil {
		fmt.Fprintln(os.Stderr, "FAIL:", err)
		os.Exit(1)
	}
	fmt.Printf("PASS player=%d gate=%s group=%d game=%d epoch=%d pong=%v echoes=%d payloads=[%s]\n",
		res.PlayerID, res.Gateway, res.Group, res.GameInstance, res.Epoch,
		res.PongReceived, len(res.Echoes), strings.Join(res.Echoes, ", "))
}
