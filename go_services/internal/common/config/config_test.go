package config

import (
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

const (
	appLogin = 5
	appMail  = 6
	appChat  = 7
)

const minimalYml = `cluster: "${GB_CLUSTER}"
bind_ip: "${GB_BIND_IP}"
port_stride: 100
port_bases:
  tcp: 11000
  http: 20000
  admin: 30000
  go_http: 18000
service_types:
  1: { name: db,      kind: cpp, kinds: [tcp, http, admin] }
  2: { name: game,    kind: cpp, kinds: [tcp, admin] }
  3: { name: scene,   kind: cpp, kinds: [tcp, admin] }
  4: { name: gateway, kind: cpp, kinds: [tcp, admin] }
  5: { name: login,   kind: go,  kinds: [go_http] }
  6: { name: mail,    kind: go,  kinds: [go_http] }
  7: { name: chat,    kind: go,  kinds: [go_http] }
instances:
  db:      [1]
  game:    [1]
  scene:   [1]
  gateway: [1]
  login:   [1]
  mail:    [1]
  chat:    [1]
nats:
  url: "${GB_NATS_URL}"
`

const minimalEnv = `GB_CLUSTER=win_dev
GB_BIND_IP=127.0.0.1
GB_NATS_URL=nats://127.0.0.1:4222
GB_ADMIN_TOKEN=0123456789abcdef
`

func writeFiles(t *testing.T, yml, env string) (string, string) {
	t.Helper()
	dir := t.TempDir()
	ymlPath := filepath.Join(dir, "config.yml")
	envPath := filepath.Join(dir, ".env")
	if err := os.WriteFile(ymlPath, []byte(yml), 0o600); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(envPath, []byte(env), 0o600); err != nil {
		t.Fatal(err)
	}
	return ymlPath, envPath
}

func clearEnv(t *testing.T) {
	t.Helper()
	for _, k := range []string{
		"SVC_NAME", "SVC_HTTP_ADDR", "SVC_NATS_URL", "SVC_NATS_QUEUE",
		"SVC_REQUEST_TIMEOUT", "SVC_SHUTDOWN_TIMEOUT", "SVC_LOG_LEVEL",
		"SVC_LOG_DIR", "GB_LOG_ROOT",
		"SVC_LOGIN_IP_LIMIT", "SVC_LOGIN_IP_WINDOW",
		"SVC_LOGIN_USER_LIMIT", "SVC_LOGIN_USER_WINDOW",
		"SVC_REGISTER_IP_LIMIT", "SVC_REGISTER_IP_WINDOW",
		"GB_INSTANCE_ID", "GB_NATS_URL", "GB_BIND_IP", "GB_ADVERTISE_IP", "GB_LOGIN_DB_HTTP_ADDR",
		"GB_CLUSTER", "GB_ADMIN_TOKEN",
	} {
		old, existed := os.LookupEnv(k)
		if err := os.Unsetenv(k); err != nil {
			t.Fatalf("unset %s: %v", k, err)
		}
		t.Cleanup(func() {
			if existed {
				_ = os.Setenv(k, old)
			} else {
				_ = os.Unsetenv(k)
			}
		})
	}
}

func TestParseDotEnv(t *testing.T) {
	m, err := parseDotEnv("# comment\n\nexport GB_A=1\nGB_B = \"two words\" # trailing\nGB_C='single'\nGB_EMPTY=\n")
	if err != nil {
		t.Fatal(err)
	}
	if m["GB_A"] != "1" || m["GB_B"] != "two words" || m["GB_C"] != "single" || m["GB_EMPTY"] != "" {
		t.Fatalf("parse result: %+v", m)
	}
	for _, bad := range []string{"BAD KEY=x\n", "NOEQUALS\n", "GB_X=\"unclosed\n"} {
		if _, err := parseDotEnv(bad); err == nil {
			t.Errorf("expected error for %q", bad)
		}
	}
}

func TestLoadFromBasics(t *testing.T) {
	clearEnv(t)
	yml, env := writeFiles(t, minimalYml, minimalEnv)
	cfg, err := LoadFrom(yml, env, appMail, "mail")
	if err != nil {
		t.Fatalf("LoadFrom: %v", err)
	}
	if cfg.AppType != appMail || cfg.ServiceName != "mail" || cfg.HTTPAddr != ":18600" || cfg.Cluster != "win_dev" {
		t.Errorf("unexpected cfg: %+v", cfg)
	}
	if cfg.NatsURL != "nats://127.0.0.1:4222" || cfg.NatsQueueGroup != "mail-svc" {
		t.Errorf("unexpected nats cfg: %+v", cfg)
	}
	if cfg.DBHTTPAddr != "http://127.0.0.1:20100" {
		t.Errorf("derived DBHTTPAddr = %q, want http://127.0.0.1:20100", cfg.DBHTTPAddr)
	}
	if cfg.RequestTimeout != 2*time.Second || cfg.ShutdownTimeout != 10*time.Second {
		t.Errorf("unexpected timeouts: %+v", cfg)
	}
}

func TestLogDirOverridePriority(t *testing.T) {
	clearEnv(t)
	yml, env := writeFiles(t, minimalYml+"log:\n  dir: from_yml\n", minimalEnv)

	cfg, err := LoadFrom(yml, env, appMail, "mail")
	if err != nil {
		t.Fatalf("LoadFrom: %v", err)
	}
	// 相对 log.dir 按 config.yml 位置推导项目根，不再依赖进程 cwd
	if !filepath.IsAbs(cfg.LogDir) || filepath.Base(cfg.LogDir) != "from_yml" {
		t.Errorf("log.dir 应解析为项目根下的绝对路径, got %q", cfg.LogDir)
	}

	if err := os.Setenv("SVC_LOG_DIR", "from_svc_env"); err != nil {
		t.Fatal(err)
	}
	defer os.Unsetenv("SVC_LOG_DIR")
	cfg, err = LoadFrom(yml, env, appMail, "mail")
	if err != nil {
		t.Fatalf("LoadFrom(SVC_LOG_DIR): %v", err)
	}
	if !filepath.IsAbs(cfg.LogDir) || filepath.Base(cfg.LogDir) != "from_svc_env" {
		t.Errorf("SVC_LOG_DIR 覆盖后 = %q", cfg.LogDir)
	}

	// GB_LOG_ROOT 由编排脚本注入，优先级最高（把日志收拢到项目根 logs/）
	rootOverride := filepath.Join(t.TempDir(), "logs")
	if err := os.Setenv("GB_LOG_ROOT", rootOverride); err != nil {
		t.Fatal(err)
	}
	defer os.Unsetenv("GB_LOG_ROOT")
	cfg, err = LoadFrom(yml, env, appMail, "mail")
	if err != nil {
		t.Fatalf("LoadFrom(GB_LOG_ROOT): %v", err)
	}
	if cfg.LogDir != rootOverride {
		t.Errorf("GB_LOG_ROOT 覆盖后 = %q, want %q", cfg.LogDir, rootOverride)
	}
}

func TestDifferentAppTypesDifferentPorts(t *testing.T) {
	clearEnv(t)
	yml, env := writeFiles(t, minimalYml, minimalEnv)
	loginCfg, err := LoadFrom(yml, env, appLogin, "login")
	if err != nil {
		t.Fatalf("LoadFrom(login): %v", err)
	}
	chatCfg, err := LoadFrom(yml, env, appChat, "chat")
	if err != nil {
		t.Fatalf("LoadFrom(chat): %v", err)
	}
	if loginCfg.HTTPAddr != ":18500" || chatCfg.HTTPAddr != ":18700" {
		t.Errorf("login=%q chat=%q, want :18500 / :18700", loginCfg.HTTPAddr, chatCfg.HTTPAddr)
	}
	if loginCfg.NatsQueueGroup != "login-svc" || chatCfg.NatsQueueGroup != "chat-svc" {
		t.Errorf("queue groups: login=%q chat=%q", loginCfg.NatsQueueGroup, chatCfg.NatsQueueGroup)
	}
}

func TestDBHTTPAddrOverrideAndBindIP(t *testing.T) {
	clearEnv(t)
	yml, env := writeFiles(t, minimalYml, strings.Replace(minimalEnv, "GB_BIND_IP=127.0.0.1", "GB_BIND_IP=0.0.0.0", 1))
	cfg, err := LoadFrom(yml, env, appLogin, "login")
	if err != nil {
		t.Fatalf("LoadFrom: %v", err)
	}
	if cfg.DBHTTPAddr != "http://127.0.0.1:20100" {
		t.Errorf("wildcard bind_ip should map to loopback, got %q", cfg.DBHTTPAddr)
	}
	t.Setenv("GB_LOGIN_DB_HTTP_ADDR", "http://db-host:20100")
	cfg, err = LoadFrom(yml, env, appLogin, "login")
	if err != nil {
		t.Fatalf("LoadFrom override: %v", err)
	}
	if cfg.DBHTTPAddr != "http://db-host:20100" {
		t.Errorf("override ignored, got %q", cfg.DBHTTPAddr)
	}
}

func TestProcessEnvTakesPriority(t *testing.T) {
	clearEnv(t)
	t.Setenv("GB_NATS_URL", "nats://process-env:4222")
	t.Setenv("SVC_NAME", "from-process")
	yml, env := writeFiles(t, minimalYml, minimalEnv+"SVC_NAME=from-dotenv\nSVC_REQUEST_TIMEOUT=7s\n")
	cfg, err := LoadFrom(yml, env, appMail, "mail")
	if err != nil {
		t.Fatalf("LoadFrom: %v", err)
	}
	if cfg.NatsURL != "nats://process-env:4222" {
		t.Errorf("process env should win, got %q", cfg.NatsURL)
	}
	if cfg.ServiceName != "from-process" {
		t.Errorf("process env should win, got %q", cfg.ServiceName)
	}
	if cfg.RequestTimeout != 7*time.Second {
		t.Errorf("dotenv fallback failed: %s", cfg.RequestTimeout)
	}
}

func TestDotEnvFallback(t *testing.T) {
	clearEnv(t)
	yml, env := writeFiles(t, minimalYml, minimalEnv)
	cfg, err := LoadFrom(yml, env, appMail, "mail")
	if err != nil {
		t.Fatalf("LoadFrom: %v", err)
	}
	if cfg.NatsURL != "nats://127.0.0.1:4222" {
		t.Errorf("dotenv fallback failed: %q", cfg.NatsURL)
	}
	if cfg.ServiceName != "mail" {
		t.Errorf("dotenv/default fallback failed: %q", cfg.ServiceName)
	}
}

func TestMissingKeyFailsFast(t *testing.T) {
	clearEnv(t)
	yml, env := writeFiles(t, minimalYml, "GB_CLUSTER=win_dev\nGB_BIND_IP=127.0.0.1\n")
	_, err := LoadFrom(yml, env, appMail, "mail")
	if err == nil || !strings.Contains(err.Error(), "${GB_NATS_URL}") ||
		!strings.Contains(err.Error(), "config.yml:") {
		t.Fatalf("err = %v, want config.yml path + key name", err)
	}
}

func TestRecursiveExpansion(t *testing.T) {
	clearEnv(t)
	yml, env := writeFiles(t,
		"cluster: \"win_dev\"\nbind_ip: \"${GB_BIND_IP}\"\nport_stride: 100\nport_bases:\n  go_http: 18000\nservice_types:\n  6: { name: mail, kinds: [go_http] }\ninstances:\n  mail: [1]\nnats:\n  url: \"${OUTER}\"\n",
		"GB_BIND_IP=127.0.0.1\nGB_NATS_URL=nats://127.0.0.1:4222\nGB_ADMIN_TOKEN=0123456789abcdef\nOUTER=\"${GB_NATS_URL}\"\n")
	cfg, err := LoadFrom(yml, env, appMail, "mail")
	if err != nil {
		t.Fatalf("LoadFrom: %v", err)
	}
	if cfg.NatsURL != "nats://127.0.0.1:4222" {
		t.Errorf("recursive expansion failed: %q", cfg.NatsURL)
	}
}

func TestPortFormulaAndInstanceID(t *testing.T) {
	clearEnv(t)
	yml, env := writeFiles(t, strings.Replace(minimalYml, "mail:    [1]", "mail:    [1, 2]", 1), minimalEnv+"GB_INSTANCE_ID=2\n")
	cfg, err := LoadFrom(yml, env, appMail, "mail")
	if err != nil {
		t.Fatalf("LoadFrom: %v", err)
	}
	if cfg.ServiceID != 2 || cfg.HTTPAddr != ":18601" {
		t.Errorf("port formula failed: id=%d addr=%q", cfg.ServiceID, cfg.HTTPAddr)
	}
}

// kcp 是 scene 的客户端直连端点：Go 服务自己不监听，但必须能加载含 kcp 的 config.yml，
// 否则 port_bases.kcp 会让 login/mail/chat 启动时配置校验失败。
func TestKCPEndpointKindAccepted(t *testing.T) {
	clearEnv(t)
	yml := strings.Replace(minimalYml, "  go_http: 18000", "  go_http: 18000\n  kcp: 12000", 1)
	yml = strings.Replace(yml, "3: { name: scene,   kind: cpp, kinds: [tcp, admin] }",
		"3: { name: scene,   kind: cpp, kinds: [tcp, kcp, admin] }", 1)
	ymlPath, envPath := writeFiles(t, yml, minimalEnv)
	if _, err := LoadFrom(ymlPath, envPath, appMail, "mail"); err != nil {
		t.Fatalf("Go 服务应能加载含 kcp 端点的 config.yml: %v", err)
	}

	// 端口公式与 C++ 一致：port_bases.kcp + app_type * port_stride + (instance_id - 1)
	flat := map[string]string{
		"port_stride":             "100",
		"bind_ip":                 "127.0.0.1",
		"port_bases.kcp":          "12000",
		"service_types.3.name":    "scene",
		"service_types.3.kinds.0": "kcp",
		"instances.scene.0":       "1",
	}
	eps, err := buildEndpoints(flat)
	if err != nil {
		t.Fatalf("buildEndpoints: %v", err)
	}
	if len(eps) != 1 || eps[0].Kind != "kcp" || eps[0].Port != 12300 {
		t.Errorf("kcp 端点 = %+v, want scene[1].kcp:12300", eps)
	}
}

func TestPortConflictAndUnknownService(t *testing.T) {
	clearEnv(t)
	cases := []struct {
		name string
		yml  string
		want string
	}{
		{"port conflict", "cluster: \"win_dev\"\nbind_ip: \"${GB_BIND_IP}\"\nport_stride: 100\nport_bases:\n  tcp: 11000\nservice_types:\n  4: { name: gateway, kinds: [tcp] }\ninstances:\n  gateway: [1, 1]\n", "端口冲突"},
		{"unknown service", "cluster: \"win_dev\"\nbind_ip: \"${GB_BIND_IP}\"\nport_stride: 100\nport_bases:\n  tcp: 11000\nservice_types:\n  4: { name: gateway, kinds: [tcp] }\ninstances:\n  ghost: [1]\n", "未在 service_types 中登记"},
		{"bad app_type", "cluster: \"win_dev\"\nbind_ip: \"${GB_BIND_IP}\"\nport_stride: 100\nport_bases:\n  tcp: 11000\nservice_types:\n  xx: { name: gateway, kinds: [tcp] }\ninstances:\n  gateway: [1]\n", "service_types 的键"},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			yml, env := writeFiles(t, tc.yml, "GB_BIND_IP=127.0.0.1\n")
			_, err := LoadFrom(yml, env, 4, "gateway")
			if err == nil || !strings.Contains(err.Error(), tc.want) {
				t.Fatalf("err = %v, want %q", err, tc.want)
			}
		})
	}
}

func TestEnvOnlyFallback(t *testing.T) {
	clearEnv(t)
	t.Setenv("GB_ADMIN_TOKEN", "0123456789abcdef")
	cfg, err := loadFromEnvOnly(appMail, "mail")
	if err != nil {
		t.Fatalf("loadFromEnvOnly: %v", err)
	}
	if cfg.AppType != appMail || cfg.ServiceName != "mail" || cfg.HTTPAddr != ":8080" || cfg.Cluster != "default" {
		t.Errorf("unexpected defaults: %+v", cfg)
	}
	if cfg.NatsQueueGroup != "mail-svc" {
		t.Errorf("unexpected default queue group: %q", cfg.NatsQueueGroup)
	}
	if cfg.DBHTTPAddr != "http://127.0.0.1:20100" {
		t.Errorf("unexpected default DBHTTPAddr: %q", cfg.DBHTTPAddr)
	}
	t.Setenv("SVC_NAME", "chat")
	t.Setenv("SVC_HTTP_ADDR", "127.0.0.1:18080")
	t.Setenv("SVC_REQUEST_TIMEOUT", "500ms")
	t.Setenv("SVC_LOG_LEVEL", "debug")
	cfg, err = loadFromEnvOnly(appChat, "chat")
	if err != nil {
		t.Fatalf("loadFromEnvOnly: %v", err)
	}
	if cfg.ServiceName != "chat" || cfg.HTTPAddr != "127.0.0.1:18080" || cfg.RequestTimeout != 500*time.Millisecond {
		t.Errorf("unexpected cfg: %+v", cfg)
	}
}

func TestValidateRejectsBadConfig(t *testing.T) {
	t.Setenv("GB_ADMIN_TOKEN", "0123456789abcdef")
	cases := []struct {
		name   string
		mutate func(*Config)
		want   string
	}{
		{"bad app type", func(c *Config) { c.AppType = 0 }, "APP_TYPE"},
		{"empty service name", func(c *Config) { c.ServiceName = " " }, "SVC_NAME"},
		{"bad instance id", func(c *Config) { c.ServiceID = -1 }, "GB_INSTANCE_ID"},
		{"missing port", func(c *Config) { c.HTTPAddr = "8080" }, "SVC_HTTP_ADDR"},
		{"port out of range", func(c *Config) { c.HTTPAddr = "127.0.0.1:70000" }, "SVC_HTTP_ADDR"},
		{"bad nats url", func(c *Config) { c.NatsURL = "http://127.0.0.1:4222" }, "SVC_NATS_URL"},
		{"nats url missing host", func(c *Config) { c.NatsURL = "nats://" }, "SVC_NATS_URL"},
		{"empty nats entry", func(c *Config) { c.NatsURL = "nats://127.0.0.1:4222,,nats://127.0.0.1:4223" }, "SVC_NATS_URL"},
		{"empty queue", func(c *Config) { c.NatsQueueGroup = "" }, "SVC_NATS_QUEUE"},
		{"zero request timeout", func(c *Config) { c.RequestTimeout = 0 }, "SVC_REQUEST_TIMEOUT"},
		{"negative shutdown", func(c *Config) { c.ShutdownTimeout = -time.Second }, "SVC_SHUTDOWN_TIMEOUT"},
		{"bad log level", func(c *Config) { c.LogLevel = "verbose" }, "SVC_LOG_LEVEL"},
		{"bad db http addr", func(c *Config) { c.DBHTTPAddr = "127.0.0.1:20100" }, "GB_LOGIN_DB_HTTP_ADDR"},
		{"empty cluster", func(c *Config) { c.Cluster = "" }, "cluster"},
		{"bad cluster uppercase", func(c *Config) { c.Cluster = "Win_dev" }, "cluster"},
		{"bad cluster reserved", func(c *Config) { c.Cluster = "broadcast" }, "cluster"},
		{"empty admin token", func(c *Config) { c.AdminToken = "" }, "admin.token"},
		{"short admin token", func(c *Config) { c.AdminToken = "too-short" }, "admin.token"},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			cfg, err := loadFromEnvOnly(appMail, "mail")
			if err != nil {
				t.Fatalf("baseline: %v", err)
			}
			tc.mutate(&cfg)
			err = cfg.Validate()
			if err == nil || !strings.Contains(err.Error(), tc.want) {
				t.Fatalf("Validate err = %v, want substring %q", err, tc.want)
			}
		})
	}
}

func TestLoadRejectsBadDuration(t *testing.T) {
	clearEnv(t)
	t.Setenv("SVC_REQUEST_TIMEOUT", "abc")
	if _, err := loadFromEnvOnly(appMail, "mail"); err == nil || !strings.Contains(err.Error(), "SVC_REQUEST_TIMEOUT") {
		t.Fatalf("err = %v, want SVC_REQUEST_TIMEOUT error", err)
	}
}

func TestAdvertiseIP(t *testing.T) {
	clearEnv(t)
	yml := strings.Replace(minimalYml, `bind_ip: "${GB_BIND_IP}"`,
		`bind_ip: "${GB_BIND_IP}"`+"\n"+`advertise_ip: "${GB_ADVERTISE_IP}"`, 1)

	cases := []struct {
		name string
		yml  string
		env  string
		want string
	}{
		{"显式宣告地址", yml, minimalEnv + "GB_ADVERTISE_IP=192.168.31.124\n", "192.168.31.124"},
		{"通配宣告地址回退回环", yml, minimalEnv + "GB_ADVERTISE_IP=0.0.0.0\n", "127.0.0.1"},
		{"未配置时回退 bind_ip", minimalYml, minimalEnv, "127.0.0.1"},
		{"env-only 模式读 GB_ADVERTISE_IP", "", "GB_ADVERTISE_IP=10.0.0.7\nGB_ADMIN_TOKEN=0123456789abcdef\n", "10.0.0.7"},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			var cfg Config
			var err error
			if tc.yml == "" {
				t.Setenv("GB_ADVERTISE_IP", "10.0.0.7")
				t.Setenv("GB_ADMIN_TOKEN", "0123456789abcdef")
				cfg, err = loadFromEnvOnly(appLogin, "login")
			} else {
				ymlPath, envPath := writeFiles(t, tc.yml, tc.env)
				cfg, err = LoadFrom(ymlPath, envPath, appLogin, "login")
			}
			if err != nil {
				t.Fatalf("Load: %v", err)
			}
			if cfg.AdvertiseIP != tc.want {
				t.Errorf("AdvertiseIP = %q, want %q", cfg.AdvertiseIP, tc.want)
			}
		})
	}
}

func TestConfigGroupAlwaysUngrouped(t *testing.T) {
	clearEnv(t)
	// 旧配置里的 groups 段已废弃：即使文件里还残留，Go 服务也不分组（不写组键）。
	yml := strings.Replace(minimalYml,
		"4: { name: gateway, kind: cpp, kinds: [tcp, admin] }",
		"4: { name: gateway, kind: cpp, kinds: [tcp, admin, go_http] }", 1)
	yml += "groups:\n  1: { weight: 1, game: [1], gateway: [1] }\n"
	ymlPath, envPath := writeFiles(t, yml, minimalEnv)

	cfg, err := LoadFrom(ymlPath, envPath, 4, "gateway")
	if err != nil {
		t.Fatalf("LoadFrom: %v", err)
	}
	if cfg.Group != -1 {
		t.Errorf("gateway[1] Group = %d, want -1", cfg.Group)
	}
	cfgLogin, err := LoadFrom(ymlPath, envPath, appLogin, "login")
	if err != nil {
		t.Fatalf("LoadFrom login: %v", err)
	}
	if cfgLogin.Group != -1 {
		t.Errorf("login[1] Group = %d, want -1", cfgLogin.Group)
	}
}

func TestConfigOptionalMongoKeys(t *testing.T) {
	clearEnv(t)
	for _, k := range []string{"GB_MONGO_HOST", "GB_MONGO_PORT", "GB_MONGO_USER", "GB_MONGO_PASSWORD", "GB_MONGO_AUTH_SOURCE"} {
		t.Setenv(k, "")
		os.Unsetenv(k)
	}
	yml := minimalYml + `mongodb:
  host: "${GB_MONGO_HOST}"
  port: "${GB_MONGO_PORT}"
  user: "${GB_MONGO_USER}"
  password: "${GB_MONGO_PASSWORD}"
  auth_source: "${GB_MONGO_AUTH_SOURCE}"
`
	ymlPath, envPath := writeFiles(t, yml, minimalEnv)
	if _, err := LoadFrom(ymlPath, envPath, appLogin, "login"); err != nil {
		t.Fatalf("未定义的 GB_MONGO_* 应按空串处理: %v", err)
	}
}

func TestLoginRateLimitConfigurable(t *testing.T) {
	clearEnv(t)
	ymlPath, envPath := writeFiles(t, minimalYml, minimalEnv)
	cfg, err := LoadFrom(ymlPath, envPath, appLogin, "login")
	if err != nil {
		t.Fatalf("LoadFrom defaults: %v", err)
	}
	if want := DefaultLoginRateLimitConfig(); cfg.LoginRateLimit != want {
		t.Fatalf("defaults = %+v, want %+v", cfg.LoginRateLimit, want)
	}

	ymlWithLimits := minimalYml + `login:
  rate_limit:
    login_ip: { max: 5, window: 30s }
    login_user: { max: 0, window: 1m }
    register_ip: { max: 12, window: 2m }
`
	ymlPath, envPath = writeFiles(t, ymlWithLimits, minimalEnv)
	cfg, err = LoadFrom(ymlPath, envPath, appLogin, "login")
	if err != nil {
		t.Fatalf("LoadFrom with login.rate_limit: %v", err)
	}
	want := LoginRateLimitConfig{
		LoginIPMax:       5,
		LoginIPWindow:    30 * time.Second,
		LoginUserMax:     0,
		LoginUserWindow:  time.Minute,
		RegisterIPMax:    12,
		RegisterIPWindow: 2 * time.Minute,
	}
	if cfg.LoginRateLimit != want {
		t.Fatalf("configured = %+v, want %+v", cfg.LoginRateLimit, want)
	}

	// 环境变量优先于 config.yml；max=0 表示关闭该维度限流。
	t.Setenv("SVC_LOGIN_IP_LIMIT", "7")
	t.Setenv("SVC_LOGIN_IP_WINDOW", "2m")
	t.Setenv("SVC_LOGIN_USER_LIMIT", "3")
	t.Setenv("SVC_REGISTER_IP_LIMIT", "0")
	cfg, err = LoadFrom(ymlPath, envPath, appLogin, "login")
	if err != nil {
		t.Fatalf("LoadFrom with env overrides: %v", err)
	}
	want = LoginRateLimitConfig{
		LoginIPMax:       7,
		LoginIPWindow:    2 * time.Minute,
		LoginUserMax:     3,
		LoginUserWindow:  time.Minute,
		RegisterIPMax:    0,
		RegisterIPWindow: 2 * time.Minute,
	}
	if cfg.LoginRateLimit != want {
		t.Fatalf("env overrides = %+v, want %+v", cfg.LoginRateLimit, want)
	}
}

func TestLoginRateLimitValidation(t *testing.T) {
	clearEnv(t)
	t.Setenv("GB_ADMIN_TOKEN", "0123456789abcdef")
	cases := []struct {
		name   string
		mutate func(*Config)
		want   string
	}{
		{"negative max", func(c *Config) { c.LoginRateLimit.LoginIPMax = -1 }, "login.rate_limit.login_ip.max"},
		{"zero window", func(c *Config) { c.LoginRateLimit.LoginUserWindow = 0 }, "login.rate_limit.login_user.window"},
		{"negative window", func(c *Config) { c.LoginRateLimit.RegisterIPWindow = -time.Second }, "login.rate_limit.register_ip.window"},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			cfg, err := loadFromEnvOnly(appLogin, "login")
			if err != nil {
				t.Fatalf("baseline: %v", err)
			}
			tc.mutate(&cfg)
			err = cfg.Validate()
			if err == nil || !strings.Contains(err.Error(), tc.want) {
				t.Fatalf("Validate err = %v, want substring %q", err, tc.want)
			}
		})
	}
}

func TestLoadRejectsBadLoginRateLimitEnv(t *testing.T) {
	clearEnv(t)
	t.Setenv("SVC_LOGIN_IP_WINDOW", "not-a-duration")
	if _, err := loadFromEnvOnly(appLogin, "login"); err == nil ||
		!strings.Contains(err.Error(), "login.rate_limit.login_ip.window") {
		t.Fatalf("err = %v, want login_ip.window error", err)
	}
}
