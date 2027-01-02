package robot

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"log/slog"
	"math/rand/v2"
	"net"
	"net/http"
	"os"
	"path/filepath"
	"sort"
	"strconv"
	"sync"
	"sync/atomic"
	"time"
)

// RunOptions 注入机器人运行时的外部依赖（便于单测与定制）。
type RunOptions struct {
	LoginBaseURL string
	HTTPDo       func(*http.Request) (*http.Response, error)
	Dial         func(network, address string, timeout time.Duration) (net.Conn, error)
	DialKCP      func(addr string, timeout time.Duration) (net.Conn, error)
	Log          *slog.Logger
	RunID        string
}

// DurationMS 以毫秒（浮点数）输出 JSON，方便报告被外部工具读取。
type DurationMS time.Duration

func (d DurationMS) MarshalJSON() ([]byte, error) {
	return []byte(strconv.FormatFloat(float64(time.Duration(d))/float64(time.Millisecond), 'f', 3, 64)), nil
}

const maxLatencySamples = 100_000

// CaseStat 是单个用例的统计结果。
type CaseStat struct {
	ID           int            `json:"id"`
	Name         string         `json:"name"`
	Count        int64          `json:"count"`
	Success      int64          `json:"success"`
	Fail         int64          `json:"fail"`
	Errors       map[string]int `json:"errors,omitempty"`
	TotalLatency DurationMS     `json:"total_latency_ms"`
	MinLatency   DurationMS     `json:"min_latency_ms"`
	MaxLatency   DurationMS     `json:"max_latency_ms"`
	P50          DurationMS     `json:"p50_ms"`
	P95          DurationMS     `json:"p95_ms"`
	P99          DurationMS     `json:"p99_ms"`

	seen    int64
	samples []time.Duration
}

// Report 是一次压测的汇总报告。
type Report struct {
	RunID           string     `json:"run_id"`
	Name            string     `json:"name"`
	StartedAt       time.Time  `json:"started_at"`
	FinishedAt      time.Time  `json:"finished_at"`
	Duration        DurationMS `json:"duration_ms"`
	VUs             int        `json:"vus"`
	TotalExecutions int64      `json:"total_executions"`
	TotalSuccess    int64      `json:"total_success"`
	TotalFail       int64      `json:"total_fail"`
	StoppedBy       string     `json:"stopped_by,omitempty"`
	Cases           []CaseStat `json:"cases"`
}

type stats struct {
	mu        sync.Mutex
	byID      map[int]*CaseStat
	order     []int
	startedAt time.Time
	totalExec int64
	totalSucc int64
	totalFail int64
}

func newStats(cases []Case) *stats {
	st := &stats{byID: make(map[int]*CaseStat), startedAt: time.Now()}
	for _, c := range cases {
		st.byID[c.ID()] = &CaseStat{ID: c.ID(), Name: c.Name(), Errors: make(map[string]int)}
		st.order = append(st.order, c.ID())
	}
	return st
}

func (st *stats) record(c Case, d time.Duration, err error) {
	st.mu.Lock()
	defer st.mu.Unlock()
	s := st.byID[c.ID()]
	if s == nil {
		return
	}
	s.Count++
	s.TotalLatency += DurationMS(d)
	s.seen++
	if len(s.samples) < maxLatencySamples {
		s.samples = append(s.samples, d)
	} else if j := rand.Int64N(s.seen); j < maxLatencySamples {
		s.samples[j] = d
	}
	if s.Count == 1 || d < time.Duration(s.MinLatency) {
		s.MinLatency = DurationMS(d)
	}
	if d > time.Duration(s.MaxLatency) {
		s.MaxLatency = DurationMS(d)
	}
	st.totalExec++
	if err == nil {
		s.Success++
		st.totalSucc++
	} else {
		s.Fail++
		st.totalFail++
		kind := ClassifyError(err)
		s.Errors[kind]++
	}
}

func (st *stats) errorRate() float64 {
	st.mu.Lock()
	defer st.mu.Unlock()
	if st.totalExec == 0 {
		return 0
	}
	return float64(st.totalFail) / float64(st.totalExec)
}

func (st *stats) snapshot(runID, name string, vus int, stoppedBy string) *Report {
	st.mu.Lock()
	defer st.mu.Unlock()
	rep := &Report{
		RunID: runID, Name: name, StartedAt: st.startedAt, FinishedAt: time.Now(),
		Duration: DurationMS(time.Since(st.startedAt)), VUs: vus,
		TotalExecutions: st.totalExec, TotalSuccess: st.totalSucc, TotalFail: st.totalFail,
		StoppedBy: stoppedBy,
	}
	for _, id := range st.order {
		s := st.byID[id]
		cp := *s
		cp.Errors = make(map[string]int, len(s.Errors))
		for k, v := range s.Errors {
			cp.Errors[k] = v
		}
		cp.samples = append([]time.Duration(nil), s.samples...)
		sort.Slice(cp.samples, func(i, j int) bool { return cp.samples[i] < cp.samples[j] })
		cp.P50 = DurationMS(percentile(cp.samples, 0.50))
		cp.P95 = DurationMS(percentile(cp.samples, 0.95))
		cp.P99 = DurationMS(percentile(cp.samples, 0.99))
		cp.samples = nil
		rep.Cases = append(rep.Cases, cp)
	}
	return rep
}

func percentile(sorted []time.Duration, p float64) time.Duration {
	if len(sorted) == 0 {
		return 0
	}
	idx := int(float64(len(sorted)-1) * p)
	return sorted[idx]
}

// limiter 是全局令牌桶，用于限制每秒用例执行次数。
type limiter struct {
	mu     sync.Mutex
	rate   float64
	cap    float64
	tokens float64
	last   time.Time
}

func newLimiter(qps float64) *limiter {
	return &limiter{
		rate: qps, cap: max(1, qps), tokens: max(1, qps), last: time.Now(),
	}
}

func (l *limiter) wait(ctx context.Context) error {
	for {
		l.mu.Lock()
		now := time.Now()
		l.tokens = min(l.cap, l.tokens+now.Sub(l.last).Seconds()*l.rate)
		l.last = now
		if l.tokens >= 1 {
			l.tokens--
			l.mu.Unlock()
			return nil
		}
		wait := time.Duration((1 - l.tokens) / l.rate * float64(time.Second))
		l.mu.Unlock()
		timer := time.NewTimer(wait)
		select {
		case <-ctx.Done():
			timer.Stop()
			return ctx.Err()
		case <-timer.C:
		}
	}
}

// RunSuite 按配置调度虚拟用户执行用例。
// 配置/运行期致命错误返回 error；用例执行失败计入 Report，由调用方决定退出码。
func RunSuite(ctx context.Context, cfg Config, reg *Registry, opts RunOptions) (*Report, error) {
	plan, err := BuildPlan(cfg, reg)
	if err != nil {
		return nil, err
	}
	if opts.LoginBaseURL == "" {
		return nil, errors.New("robot: 缺少 login 地址")
	}
	if opts.Log == nil {
		opts.Log = slog.Default()
	}
	runID := opts.RunID
	if runID == "" {
		runID = fmt.Sprintf("%s_%s", orDefault(cfg.Run.Name, "run"), time.Now().Format("20060102_150405"))
	}
	if opts.HTTPDo == nil {
		opts.HTTPDo = (&http.Client{Timeout: cfg.Timeouts.Step}).Do
	}
	if opts.Dial == nil {
		opts.Dial = net.DialTimeout
	}
	if opts.DialKCP == nil {
		opts.DialKCP = DialKCP
	}

	runCtx, cancel := context.WithCancel(ctx)
	defer cancel()
	if cfg.Timeouts.Total > 0 {
		var cancelTotal context.CancelFunc
		runCtx, cancelTotal = context.WithTimeout(runCtx, cfg.Timeouts.Total)
		defer cancelTotal()
	}
	if cfg.Load.Duration > 0 {
		var cancelDuration context.CancelFunc
		runCtx, cancelDuration = context.WithTimeout(runCtx, cfg.Load.Duration)
		defer cancelDuration()
	}

	st := newStats(plan.Cases)
	var lim *limiter
	if cfg.Load.QPSLimit > 0 {
		lim = newLimiter(cfg.Load.QPSLimit)
	}
	var stopFlag atomic.Bool
	var stopMu sync.Mutex
	stoppedBy := ""
	setStoppedBy := func(reason string) {
		stopMu.Lock()
		if stoppedBy == "" {
			stoppedBy = reason
		}
		stopMu.Unlock()
	}
	getStoppedBy := func() string {
		stopMu.Lock()
		defer stopMu.Unlock()
		return stoppedBy
	}

	// 进度输出
	doneProgress := make(chan struct{})
	if cfg.Report.Interval > 0 && hasFormat(cfg.Report, "console") {
		go func() {
			ticker := time.NewTicker(cfg.Report.Interval)
			defer ticker.Stop()
			for {
				select {
				case <-ticker.C:
					st.mu.Lock()
					exec, succ, fail, elapsed := st.totalExec, st.totalSucc, st.totalFail, time.Since(st.startedAt)
					st.mu.Unlock()
					tps := 0.0
					if elapsed > 0 {
						tps = float64(exec) / elapsed.Seconds()
					}
					opts.Log.Info("robot 进度", "run_id", runID, "elapsed", elapsed.Round(time.Millisecond),
						"exec", exec, "ok", succ, "fail", fail, "tps", fmt.Sprintf("%.1f", tps))
				case <-doneProgress:
					return
				}
			}
		}()
	}

	var wg sync.WaitGroup
	// 爬坡以循环起点为基准计算每个 VU 的绝对启动时刻，按「距当前时刻还差多久」等待；
	// 不能每个 i 都直接 sleep(ramp*i/VUs)，否则等待时间会累加（100 VU/10s 实际要 495s）。
	rampStart := time.Now()
launchLoop:
	for i := 0; i < plan.VUs; i++ {
		if cfg.Load.RampUp > 0 && i > 0 {
			target := time.Duration(int64(cfg.Load.RampUp) * int64(i) / int64(plan.VUs))
			if delay := target - time.Since(rampStart); delay > 0 {
				timer := time.NewTimer(delay)
				select {
				case <-runCtx.Done():
					timer.Stop()
					setStoppedBy("signal")
					break launchLoop
				case <-timer.C:
				}
			}
		}
		wg.Add(1)
		go func(vu int, acc Account) {
			defer wg.Done()
			runVU(runCtx, cfg, plan, opts, st, lim, runID, vu, acc, &stopFlag, setStoppedBy, cancel)
		}(i, plan.Accounts[i])
	}
	wg.Wait()
	close(doneProgress)
	if getStoppedBy() == "" && ctx.Err() != nil {
		setStoppedBy("signal")
	}

	rep := st.snapshot(runID, cfg.Run.Name, plan.VUs, getStoppedBy())
	if hasFormat(cfg.Report, "console") {
		for _, line := range formatReport(rep) {
			opts.Log.Info(line)
		}
	}
	if hasFormat(cfg.Report, "json") {
		path := cfg.Report.Output
		if path == "" {
			path = filepath.Join("logs", "robot", "report_"+runID+".json")
		}
		if err := writeReport(path, rep); err != nil {
			return rep, err
		}
	}
	return rep, nil
}

func newSession(cfg Config, opts RunOptions, runID string, vu int, acc Account) *Session {
	return &Session{
		VU: vu + 1, RunID: runID, Account: acc, LoginBaseURL: opts.LoginBaseURL,
		// 每个 VU 独占一段 sequence 空间（vu+1 << 32），避免多虚拟用户并发时
		// sequence 撞号导致服务端 pending 表互相覆盖、echo 回包串给别的客户端。
		Seq:     uint64(vu+1) << 32,
		Timeout: cfg.Timeouts.Step, HTTPDo: opts.HTTPDo, Dial: opts.Dial,
		DialKCP: opts.DialKCP, Log: opts.Log,
	}
}

func caseByID(plan *Plan, id int) Case {
	for _, c := range plan.Cases {
		if c.ID() == id {
			return c
		}
	}
	return nil
}

// handleCaseError 统一处理失败策略与熔断，返回是否继续执行后续用例。
func handleCaseError(
	cfg Config, c Case, err error, st *stats, stopFlag *atomic.Bool,
	setStoppedBy func(string), cancel context.CancelFunc, forceContinue bool,
) bool {
	if cfg.OnError.ErrorRateStop > 0 && st.errorRate() >= cfg.OnError.ErrorRateStop {
		stopFlag.Store(true)
		setStoppedBy("error_rate")
		cancel()
		return false
	}
	if forceContinue {
		return true
	}
	switch cfg.OnError.Policy {
	case "abort_vu":
		return false
	case "fail_fast":
		stopFlag.Store(true)
		setStoppedBy("fail_fast")
		cancel()
		return false
	case "continue":
		return true
	default:
		return false
	}
}

// runCaseList 在一个 Session 上按顺序执行整条用例链，返回是否全部成功。
// 致命中止（信号、熔断、fail_fast）通过 ctx / stopFlag 反映；
// requireAllOK=true 用于重连上线，任一步失败都返回 false 以便继续重试。
func runCaseList(
	ctx context.Context, cfg Config, plan *Plan, opts RunOptions, st *stats, lim *limiter,
	s *Session, stopFlag *atomic.Bool, setStoppedBy func(string),
	cancel context.CancelFunc, requireAllOK bool,
) bool {
	allOK := true
	for _, c := range plan.Cases {
		if ctx.Err() != nil || stopFlag.Load() {
			return false
		}
		if lim != nil {
			if err := lim.wait(ctx); err != nil {
				return false
			}
		}
		d, err := executeCase(ctx, cfg, c, s)
		if isShutdownError(ctx, err) {
			return false
		}
		st.record(c, d, err)
		if err == nil {
			continue
		}
		allOK = false
		if requireAllOK {
			_ = handleCaseError(cfg, c, err, st, stopFlag, setStoppedBy, cancel, true)
			if ctx.Err() != nil || stopFlag.Load() {
				return false
			}
			continue
		}
		if !handleCaseError(cfg, c, err, st, stopFlag, setStoppedBy, cancel, false) {
			return false
		}
	}
	return allOK && ctx.Err() == nil && !stopFlag.Load()
}

func runVU(
	ctx context.Context, cfg Config, plan *Plan, opts RunOptions, st *stats, lim *limiter,
	runID string, vu int, acc Account, stopFlag *atomic.Bool,
	setStoppedBy func(string), cancel context.CancelFunc,
) {
	if cfg.KeepAlive.Enabled {
		runVUKeepAlive(ctx, cfg, plan, opts, st, lim, runID, vu, acc, stopFlag, setStoppedBy, cancel)
		return
	}
	for iter := 0; ; iter++ {
		if ctx.Err() != nil || stopFlag.Load() {
			return
		}
		if cfg.Load.Iterations > 0 && iter >= cfg.Load.Iterations {
			return
		}
		if iter > 0 && cfg.Load.ThinkTime.Max > 0 {
			d := cfg.Load.ThinkTime.Min
			if cfg.Load.ThinkTime.Max > cfg.Load.ThinkTime.Min {
				d += time.Duration(rand.Int64N(int64(cfg.Load.ThinkTime.Max - cfg.Load.ThinkTime.Min)))
			}
			timer := time.NewTimer(d)
			select {
			case <-ctx.Done():
				timer.Stop()
				return
			case <-timer.C:
			}
		}
		s := newSession(cfg, opts, runID, vu, acc)
		runCaseList(ctx, cfg, plan, opts, st, lim, s, stopFlag, setStoppedBy, cancel, false)
		s.Close()
	}
}

// runVUKeepAlive 常驻在线：执行一次用例链上线后保持 TCP 连接，
// 按 ping_interval 发心跳、按 echo_interval 发业务消息，断线可自动重连。
func runVUKeepAlive(
	ctx context.Context, cfg Config, plan *Plan, opts RunOptions, st *stats, lim *limiter,
	runID string, vu int, acc Account, stopFlag *atomic.Bool,
	setStoppedBy func(string), cancel context.CancelFunc,
) {
	pingCase := caseByID(plan, caseIDHeartbeat)
	echoCase := caseByID(plan, caseIDClientEcho)
	echoCfg := cfg
	if cfg.KeepAlive.EchoMessages > 0 && echoCase != nil {
		params := make(map[string]any, len(cfg.CasesParams[caseIDClientEcho])+1)
		for k, v := range cfg.CasesParams[caseIDClientEcho] {
			params[k] = v
		}
		params["messages"] = cfg.KeepAlive.EchoMessages
		// cfg 由所有 VU 共享；只复制外层 map 后替换本 VU 的 echo 参数，避免并发写共享 map。
		casesParams := make(map[int]map[string]any, len(cfg.CasesParams)+1)
		for id, p := range cfg.CasesParams {
			casesParams[id] = p
		}
		casesParams[caseIDClientEcho] = params
		echoCfg.CasesParams = casesParams
	}

	s := newSession(cfg, opts, runID, vu, acc)
	runCaseList(ctx, cfg, plan, opts, st, lim, s, stopFlag, setStoppedBy, cancel, false)
	if ctx.Err() != nil || stopFlag.Load() {
		s.Close()
		return
	}
	defer func() {
		if s != nil {
			s.Close()
		}
	}()

	pingTicker := time.NewTicker(cfg.KeepAlive.PingInterval)
	defer pingTicker.Stop()
	var echoCh <-chan time.Time
	if cfg.KeepAlive.EchoInterval > 0 {
		echoTicker := time.NewTicker(cfg.KeepAlive.EchoInterval)
		defer echoTicker.Stop()
		echoCh = echoTicker.C
	}

	consecutiveTimeouts := 0
	step := func(c Case, useCfg Config) bool {
		if c == nil || ctx.Err() != nil || stopFlag.Load() {
			return false
		}
		if lim != nil {
			if err := lim.wait(ctx); err != nil {
				return false
			}
		}
		d, err := executeCase(ctx, useCfg, c, s)
		if isShutdownError(ctx, err) {
			return false
		}
		st.record(c, d, err)
		if err == nil {
			consecutiveTimeouts = 0
			return true
		}
		if ctx.Err() != nil || stopFlag.Load() {
			return false
		}
		kind := ClassifyError(err)
		opts.Log.Warn("robot 保活步骤失败", "vu", vu+1, "case", c.ID(), "kind", kind, "err", err)
		// 偶发读超时（服务端繁忙/丢包）不等于 TCP 断链，立即重连会造成连接风暴；
		// 仅真实网络断链，或连续 3 次超时疑似假死时才重连。
		if cfg.KeepAlive.Reconnect &&
			(kind == ErrKindNetwork || (kind == ErrKindTimeout && consecutiveTimeouts >= 2)) {
			consecutiveTimeouts = 0
			s.Close()
			s = reconnectSession(ctx, cfg, plan, opts, st, lim, runID, vu, acc,
				stopFlag, setStoppedBy, cancel)
			return s != nil
		}
		if kind == ErrKindTimeout {
			consecutiveTimeouts++
			return true
		}
		consecutiveTimeouts = 0
		return handleCaseError(cfg, c, err, st, stopFlag, setStoppedBy, cancel, false)
	}

	for {
		select {
		case <-ctx.Done():
			return
		case <-pingTicker.C:
			if !step(pingCase, cfg) {
				return
			}
			// 已进入场景片的直连 KCP 连接同样要有心跳：scene 按 heartbeat.client
			// 判定半开连接，长期不发 ping 会被移出场景片并关闭会话。
			if s != nil && s.SceneConn != nil && s.SceneEntered {
				if err := s.ScenePingPong(ctx); err != nil {
					if isShutdownError(ctx, err) {
						return
					}
					opts.Log.Warn("robot 场景保活心跳失败，关闭 scene 直连", "vu", vu+1, "err", err)
					s.CloseScene()
				}
			}
		case <-echoCh:
			if !step(echoCase, echoCfg) {
				return
			}
		}
	}
}

// reconnectSession 反复尝试重新上线，直到成功、超时或全局停止。
func reconnectSession(
	ctx context.Context, cfg Config, plan *Plan, opts RunOptions, st *stats, lim *limiter,
	runID string, vu int, acc Account, stopFlag *atomic.Bool,
	setStoppedBy func(string), cancel context.CancelFunc,
) *Session {
	delay := cfg.KeepAlive.ReconnectDelay
	if delay <= 0 {
		delay = 3 * time.Second
	}
	for {
		if ctx.Err() != nil || stopFlag.Load() {
			return nil
		}
		opts.Log.Warn("robot 与 gate 连接断开，准备重连",
			"vu", vu+1, "account", acc.Username, "delay", delay)
		timer := time.NewTimer(delay)
		select {
		case <-ctx.Done():
			timer.Stop()
			return nil
		case <-timer.C:
		}
		if ctx.Err() != nil || stopFlag.Load() {
			return nil
		}
		s := newSession(cfg, opts, runID, vu, acc)
		if runCaseList(ctx, cfg, plan, opts, st, lim, s, stopFlag, setStoppedBy, cancel, true) {
			return s
		}
		s.Close()
		if ctx.Err() != nil || stopFlag.Load() {
			return nil
		}
	}
}

func executeCase(ctx context.Context, cfg Config, c Case, s *Session) (time.Duration, error) {
	start := time.Now()
	var lastErr error
	for attempt := 0; attempt <= cfg.OnError.Retries; attempt++ {
		stepCtx, cancel := context.WithTimeout(ctx, cfg.Timeouts.Step)
		err := c.Run(stepCtx, s, cfg.CasesParams[c.ID()])
		cancel()
		if err == nil {
			return time.Since(start), nil
		}
		if ctx.Err() != nil {
			return time.Since(start), ctx.Err()
		}
		lastErr = err
		if attempt < cfg.OnError.Retries {
			wait := cfg.OnError.RetryInterval
			if wait <= 0 {
				wait = 200 * time.Millisecond
			}
			timer := time.NewTimer(wait)
			select {
			case <-ctx.Done():
				timer.Stop()
				return time.Since(start), ctx.Err()
			case <-timer.C:
			}
		}
	}
	return time.Since(start), lastErr
}

// isShutdownError 判断错误是否仅由整体停止（duration 到期 / 收到退出信号）引起，
// 这类在途步骤不应计入用例失败。额外检查 deadline 已过，覆盖 timer 尚未同步
// ctx.Err() 的极短竞态窗口。
func isShutdownError(ctx context.Context, err error) bool {
	if !errors.Is(err, context.Canceled) && !errors.Is(err, context.DeadlineExceeded) {
		return false
	}
	if ctx.Err() != nil {
		return true
	}
	dl, ok := ctx.Deadline()
	return ok && !time.Now().Before(dl)
}

func hasFormat(cfg ReportConfig, want string) bool {
	for _, f := range cfg.Format {
		if f == want {
			return true
		}
	}
	return false
}

func formatReport(rep *Report) []string {
	lines := []string{fmt.Sprintf("robot 报告 run_id=%s name=%s vus=%d elapsed=%s exec=%d ok=%d fail=%d stopped_by=%s",
		rep.RunID, rep.Name, rep.VUs, time.Duration(rep.Duration).Round(time.Millisecond),
		rep.TotalExecutions, rep.TotalSuccess, rep.TotalFail, orDefault(rep.StoppedBy, "none"))}
	for _, c := range rep.Cases {
		lines = append(lines, fmt.Sprintf("  case %2d %-14s count=%-6d ok=%-6d fail=%-6d p50=%.2fms p95=%.2fms p99=%.2fms max=%.2fms errors=%v",
			c.ID, c.Name, c.Count, c.Success, c.Fail,
			time.Duration(c.P50).Seconds()*1000, time.Duration(c.P95).Seconds()*1000,
			time.Duration(c.P99).Seconds()*1000, time.Duration(c.MaxLatency).Seconds()*1000, c.Errors))
	}
	return lines
}

func writeReport(path string, rep *Report) error {
	data, err := json.MarshalIndent(rep, "", "  ")
	if err != nil {
		return fmt.Errorf("序列化报告失败: %w", err)
	}
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		return fmt.Errorf("创建报告目录失败: %w", err)
	}
	if err := os.WriteFile(path, append(data, '\n'), 0o644); err != nil {
		return fmt.Errorf("写入报告 %s 失败: %w", path, err)
	}
	return nil
}

func orDefault(v, def string) string {
	if v == "" {
		return def
	}
	return v
}
