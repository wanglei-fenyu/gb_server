package config

import (
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

const minimalYml = `bind_ip: "${GB_BIND_IP}"
port_stride: 100
port_bases:
  tcp: 11000
  http: 20000
  admin: 30000
  go_http: 18000
service_types:
  1:   { name: dbmgr,    kind: cpp, kinds: [tcp, http, admin] }
  8:   { name: login,    kind: cpp, kinds: [tcp, http, admin] }
  32:  { name: space,    kind: cpp, kinds: [tcp, admin] }
  128: { name: gateway,  kind: cpp, kinds: [tcp, admin] }
  256: { name: template, kind: go,  kinds: [go_http] }
instances:
  login:    [1]
  gateway:  [1]
  space:    [1]
  dbmgr:    [1]
  template: [1]
nats:
  url: "${GB_NATS_URL}"
`

const minimalEnv = `GB_BIND_IP=127.0.0.1
GB_NATS_URL=nats://127.0.0.1:4222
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
		"GB_INSTANCE_ID", "GB_NATS_URL", "GB_BIND_IP",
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
	cfg, err := LoadFrom(yml, env)
	if err != nil {
		t.Fatalf("LoadFrom: %v", err)
	}
	if cfg.ServiceName != "template" || cfg.HTTPAddr != ":18800" {
		t.Errorf("unexpected cfg: %+v", cfg)
	}
	if cfg.NatsURL != "nats://127.0.0.1:4222" || cfg.NatsQueueGroup != "template-svc" {
		t.Errorf("unexpected nats cfg: %+v", cfg)
	}
	if cfg.RequestTimeout != 2*time.Second || cfg.ShutdownTimeout != 10*time.Second {
		t.Errorf("unexpected timeouts: %+v", cfg)
	}
}

func TestProcessEnvTakesPriority(t *testing.T) {
	clearEnv(t)
	t.Setenv("GB_NATS_URL", "nats://process-env:4222")
	t.Setenv("SVC_NAME", "from-process")
	// 未注入的键仍从 .env 兜底
	yml, env := writeFiles(t, minimalYml, minimalEnv+"SVC_NAME=from-dotenv\nSVC_REQUEST_TIMEOUT=7s\n")
	cfg, err := LoadFrom(yml, env)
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
	cfg, err := LoadFrom(yml, env)
	if err != nil {
		t.Fatalf("LoadFrom: %v", err)
	}
	if cfg.NatsURL != "nats://127.0.0.1:4222" {
		t.Errorf("dotenv fallback failed: %q", cfg.NatsURL)
	}
	if cfg.ServiceName != "template" {
		t.Errorf("dotenv/default fallback failed: %q", cfg.ServiceName)
	}
}

func TestMissingKeyFailsFast(t *testing.T) {
	clearEnv(t)
	yml, env := writeFiles(t, minimalYml, "GB_BIND_IP=127.0.0.1\n")
	_, err := LoadFrom(yml, env)
	if err == nil || !strings.Contains(err.Error(), "${GB_NATS_URL}") ||
		!strings.Contains(err.Error(), "config.yml:") {
		t.Fatalf("err = %v, want config.yml path + key name", err)
	}
}

func TestRecursiveExpansion(t *testing.T) {
	clearEnv(t)
	yml, env := writeFiles(t,
		"bind_ip: \"${GB_BIND_IP}\"\nport_stride: 100\nport_bases:\n  go_http: 18000\nservice_types:\n  256: { name: template, kinds: [go_http] }\ninstances:\n  template: [1]\nnats:\n  url: \"${OUTER}\"\n",
		"GB_BIND_IP=127.0.0.1\nGB_NATS_URL=nats://127.0.0.1:4222\nOUTER=\"${GB_NATS_URL}\"\n")
	cfg, err := LoadFrom(yml, env)
	if err != nil {
		t.Fatalf("LoadFrom: %v", err)
	}
	if cfg.NatsURL != "nats://127.0.0.1:4222" {
		t.Errorf("recursive expansion failed: %q", cfg.NatsURL)
	}
}

func TestPortFormulaAndInstanceID(t *testing.T) {
	clearEnv(t)
	yml, env := writeFiles(t, strings.Replace(minimalYml, "template: [1]", "template: [1, 2]", 1), minimalEnv+"GB_INSTANCE_ID=2\n")
	cfg, err := LoadFrom(yml, env)
	if err != nil {
		t.Fatalf("LoadFrom: %v", err)
	}
	if cfg.ServiceID != 2 || cfg.HTTPAddr != ":18801" {
		t.Errorf("port formula failed: id=%d addr=%q", cfg.ServiceID, cfg.HTTPAddr)
	}
}

func TestPortConflictAndUnknownService(t *testing.T) {
	clearEnv(t)
	cases := []struct {
		name string
		yml  string
		want string
	}{
		{"port conflict", "bind_ip: \"${GB_BIND_IP}\"\nport_stride: 100\nport_bases:\n  tcp: 11000\nservice_types:\n  8: { name: login, kinds: [tcp] }\ninstances:\n  login: [1, 1]\n", "端口冲突"},
		{"unknown service", "bind_ip: \"${GB_BIND_IP}\"\nport_stride: 100\nport_bases:\n  tcp: 11000\nservice_types:\n  8: { name: login, kinds: [tcp] }\ninstances:\n  ghost: [1]\n", "未在 service_types 中登记"},
		{"bad app_type", "bind_ip: \"${GB_BIND_IP}\"\nport_stride: 100\nport_bases:\n  tcp: 11000\nservice_types:\n  xx: { name: login, kinds: [tcp] }\ninstances:\n  login: [1]\n", "service_types 的键"},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			yml, env := writeFiles(t, tc.yml, "GB_BIND_IP=127.0.0.1\n")
			_, err := LoadFrom(yml, env)
			if err == nil || !strings.Contains(err.Error(), tc.want) {
				t.Fatalf("err = %v, want %q", err, tc.want)
			}
		})
	}
}

func TestEnvOnlyFallback(t *testing.T) {
	clearEnv(t)
	cfg, err := loadFromEnvOnly()
	if err != nil {
		t.Fatalf("loadFromEnvOnly: %v", err)
	}
	if cfg.ServiceName != "template" || cfg.HTTPAddr != ":8080" {
		t.Errorf("unexpected defaults: %+v", cfg)
	}
	t.Setenv("SVC_NAME", "pay")
	t.Setenv("SVC_HTTP_ADDR", "127.0.0.1:18080")
	t.Setenv("SVC_REQUEST_TIMEOUT", "500ms")
	t.Setenv("SVC_LOG_LEVEL", "debug")
	cfg, err = loadFromEnvOnly()
	if err != nil {
		t.Fatalf("loadFromEnvOnly: %v", err)
	}
	if cfg.ServiceName != "pay" || cfg.HTTPAddr != "127.0.0.1:18080" || cfg.RequestTimeout != 500*time.Millisecond {
		t.Errorf("unexpected cfg: %+v", cfg)
	}
}

func TestValidateRejectsBadConfig(t *testing.T) {
	cases := []struct {
		name   string
		mutate func(*Config)
		want   string
	}{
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
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			cfg, err := loadFromEnvOnly()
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
	if _, err := loadFromEnvOnly(); err == nil || !strings.Contains(err.Error(), "SVC_REQUEST_TIMEOUT") {
		t.Fatalf("err = %v, want SVC_REQUEST_TIMEOUT error", err)
	}
}
