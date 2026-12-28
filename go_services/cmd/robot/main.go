// cmd/robot — 可配置用例链的测试与压测机器人。
//
// 默认读取 resource/config/robot.yml（可用 -config 指定），按 run.cases 编号数组顺序
// 执行用例；每个虚拟用户独立顺序执行，支持账号范围、并发、爬坡、思考时间、
// 限流、熔断与分用例延迟报告。旧参数 -u/-p/-n/-payload/-timeout 仍可直接使用，
// 未找到配置文件时自动回退为原来的单账号全链路自测，兼容 CI 巡检。
package main

import (
	"context"
	"flag"
	"fmt"
	"log/slog"
	"os"
	"os/signal"
	"path/filepath"
	"syscall"
	"time"

	"gbserver/go_services/internal/modules/robot"
	_ "gbserver/go_services/internal/modules/robot/cases" // 注册 1..11 号用例
)

func main() {
	var (
		configPath  = flag.String("config", "", "robot.yml 路径（留空自动查找 resource/config/robot.yml）")
		loginURL    = flag.String("login", "http://127.0.0.1:18500", "login 服务 HTTP 地址")
		username    = flag.String("u", "robot", "单账号模式的测试账号（覆盖 accounts）")
		password    = flag.String("p", "robot_pass", "单账号模式的密码（覆盖 accounts）")
		count       = flag.Int("n", 3, "用例 5 client_echo 发送的消息条数")
		payload     = flag.String("payload", "hello from robot", "用例 5 client_echo 的消息前缀")
		timeout     = flag.Duration("timeout", 5*time.Second, "单步网络超时")
		casesArg    = flag.String("cases", "", "覆盖执行用例，逗号分隔编号或 @场景名，如 1,2,3,4,5")
		concurrency = flag.Int("concurrency", 0, "覆盖并发虚拟用户数")
		duration    = flag.Duration("duration", 0, "覆盖压测时长（0 表示用配置值）")
		iterations  = flag.Int("iterations", -1, "覆盖每 VU 执行轮数（-1 表示用配置值；常驻模式忽略）")
		keepAlive   = flag.Bool("keep-alive", false, "常驻在线：上线一次后保持 gate 连接并定期心跳，直到 -duration 到期或 Ctrl+C")
		pingEvery   = flag.Duration("ping-interval", 0, "覆盖 keep_alive.ping_interval（默认 5s）")
		echoEvery   = flag.Duration("echo-interval", 0, "覆盖 keep_alive.echo_interval（保活期间业务 echo 间隔，0=不发）")
		runID       = flag.String("run-id", "", "指定本次运行 ID（用于报告与 payload 追踪）")
		dryRun      = flag.Bool("dry-run", false, "仅校验配置并打印执行计划，不发起网络请求")
		listCases   = flag.Bool("list", false, "列出全部已注册用例后退出")
	)
	flag.Parse()

	log := slog.New(slog.NewTextHandler(os.Stdout, &slog.HandlerOptions{Level: slog.LevelInfo}))

	if *listCases {
		for _, c := range robot.DefaultRegistry.Sorted() {
			fmt.Printf("%2d  %-14s requires=%v\n", c.ID(), c.Name(), c.Requires())
		}
		return
	}

	set := make(map[string]bool)
	flag.Visit(func(f *flag.Flag) { set[f.Name] = true })

	var cfg robot.Config
	if *configPath != "" {
		var err error
		cfg, err = robot.LoadFile(*configPath)
		if err != nil {
			fmt.Fprintln(os.Stderr, "FAIL:", err)
			os.Exit(2)
		}
	} else if found := findDefaultConfig(); found != "" {
		var err error
		cfg, err = robot.LoadFile(found)
		if err != nil {
			fmt.Fprintln(os.Stderr, "FAIL:", err)
			os.Exit(2)
		}
	} else {
		cfg = robot.DefaultConfig()
	}

	// 命令行显式参数优先于配置文件
	if set["login"] {
		cfg.Target.LoginURL = *loginURL
	}
	if set["u"] || set["p"] {
		cfg.Accounts.Mode = "fixed"
		cfg.Accounts.List = []string{*username}
		cfg.Accounts.Password = *password
		cfg.Accounts.File = ""
		cfg.Accounts.End = 0
		cfg.Accounts.Count = 0
	}
	if set["timeout"] {
		cfg.Timeouts.Step = *timeout
	}
	if set["n"] || set["payload"] {
		if *count < 0 || *count > 1000 {
			fmt.Fprintln(os.Stderr, "-n 应在 0..1000")
			os.Exit(2)
		}
		params := cfg.CasesParams[5]
		if params == nil {
			params = make(map[string]any)
		}
		if set["n"] {
			params["messages"] = *count
		}
		if set["payload"] {
			params["payload"] = *payload
		}
		if cfg.CasesParams == nil {
			cfg.CasesParams = make(map[int]map[string]any)
		}
		cfg.CasesParams[5] = params
	}
	if set["cases"] {
		refs, err := robot.ParseCaseRefs(*casesArg)
		if err != nil {
			fmt.Fprintln(os.Stderr, "FAIL:", err)
			os.Exit(2)
		}
		cfg.Run.Cases = refs
	}
	if set["concurrency"] {
		cfg.Load.Concurrency = *concurrency
	}
	if set["duration"] {
		cfg.Load.Duration = *duration
	}
	if set["iterations"] {
		cfg.Load.Iterations = *iterations
	}
	if set["keep-alive"] {
		cfg.KeepAlive.Enabled = *keepAlive
	}
	if set["ping-interval"] {
		cfg.KeepAlive.PingInterval = *pingEvery
	}
	if set["echo-interval"] {
		cfg.KeepAlive.EchoInterval = *echoEvery
	}

	plan, err := robot.BuildPlan(cfg, robot.DefaultRegistry)
	if err != nil {
		fmt.Fprintln(os.Stderr, "FAIL:", err)
		os.Exit(2)
	}
	if *dryRun {
		mode := fmt.Sprintf("iterations=%d duration=%s", cfg.Load.Iterations, cfg.Load.Duration)
		if cfg.KeepAlive.Enabled {
			mode = fmt.Sprintf("keep_alive ping=%s echo=%s reconnect=%v duration=%s",
				cfg.KeepAlive.PingInterval, cfg.KeepAlive.EchoInterval,
				cfg.KeepAlive.Reconnect, cfg.Load.Duration)
		}
		fmt.Printf("DRY-RUN target=%s name=%s vus=%d accounts=%d mode=%s\n",
			cfg.Target.LoginURL, cfg.Run.Name, plan.VUs, len(plan.Accounts), mode)
		if len(plan.Accounts) <= 5 {
			for _, a := range plan.Accounts {
				fmt.Printf("  account=%s\n", a.Username)
			}
		} else {
			fmt.Printf("  accounts[0]=%s ... accounts[%d]=%s\n",
				plan.Accounts[0].Username, len(plan.Accounts)-1, plan.Accounts[len(plan.Accounts)-1].Username)
		}
		for i, c := range plan.Cases {
			fmt.Printf("  step %d: %2d %-14s requires=%v\n", i+1, c.ID(), c.Name(), c.Requires())
		}
		return
	}

	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()
	rep, err := robot.RunSuite(ctx, cfg, robot.DefaultRegistry, robot.RunOptions{
		LoginBaseURL: cfg.Target.LoginURL,
		Log:          log,
		RunID:        *runID,
	})
	if err != nil {
		fmt.Fprintln(os.Stderr, "FAIL:", err)
		os.Exit(1)
	}
	if rep.TotalFail > 0 {
		fmt.Fprintf(os.Stderr, "FAIL: run_id=%s exec=%d ok=%d fail=%d stopped_by=%s\n",
			rep.RunID, rep.TotalExecutions, rep.TotalSuccess, rep.TotalFail, rep.StoppedBy)
		os.Exit(1)
	}
	fmt.Printf("PASS run_id=%s exec=%d ok=%d vus=%d elapsed=%s\n",
		rep.RunID, rep.TotalExecutions, rep.TotalSuccess, rep.VUs, time.Duration(rep.Duration).Round(time.Millisecond))
}

func findDefaultConfig() string {
	dir, err := os.Getwd()
	if err == nil {
		for i := 0; i <= 6; i++ {
			p := filepath.Join(dir, "resource", "config", "robot.yml")
			if st, err := os.Stat(p); err == nil && !st.IsDir() {
				return p
			}
			parent := filepath.Dir(dir)
			if parent == dir {
				break
			}
			dir = parent
		}
	}
	if exe, err := os.Executable(); err == nil {
		dir := filepath.Dir(exe)
		for i := 0; i <= 4; i++ {
			p := filepath.Join(dir, "resource", "config", "robot.yml")
			if st, err := os.Stat(p); err == nil && !st.IsDir() {
				return p
			}
			parent := filepath.Dir(dir)
			if parent == dir {
				break
			}
			dir = parent
		}
	}
	return ""
}
