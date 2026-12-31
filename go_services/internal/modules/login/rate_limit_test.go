package login

import (
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"
	"time"
)

func TestFixedWindowLimiterAllowsUpToLimitThenRejects(t *testing.T) {
	now := time.Unix(1000, 0)
	l := newFixedWindowLimiter(100)
	l.now = func() time.Time { return now }

	for i := 0; i < 3; i++ {
		if !l.allow("k", 3, time.Minute) {
			t.Fatalf("attempt %d should be allowed", i+1)
		}
	}
	if l.allow("k", 3, time.Minute) {
		t.Fatal("4th attempt in window should be rejected")
	}

	// 推进到下一个窗口：重新计数
	now = now.Add(time.Minute)
	if !l.allow("k", 3, time.Minute) {
		t.Fatal("new window should allow again")
	}
}

func TestFixedWindowLimiterFullTableRejectsNewKeysWithoutReset(t *testing.T) {
	now := time.Unix(2000, 0)
	l := newFixedWindowLimiter(2)
	l.now = func() time.Time { return now }

	if !l.allow("a", 1, time.Minute) || !l.allow("b", 1, time.Minute) {
		t.Fatal("filling table should succeed")
	}
	// 表已满：新 key 被拒绝，不能整体清空（否则已有 key 的限流被重置）
	for i := 0; i < 10; i++ {
		if l.allow("new-"+string(rune('a'+i)), 1, time.Minute) {
			t.Fatal("new key must be rejected when table is full")
		}
	}
	if l.allow("a", 1, time.Minute) {
		t.Fatal("existing key's counter must be preserved when table is full")
	}
	if len(l.entries) != 2 {
		t.Fatalf("entries = %d, want 2 (bounded)", len(l.entries))
	}

	// 窗口过去后清理过期条目，空位可以接纳新 key
	now = now.Add(2 * time.Minute)
	if !l.allow("c", 1, time.Minute) {
		t.Fatal("expired entries should be pruned to make room for new key")
	}
}

func TestHTTPLoginRateLimited(t *testing.T) {
	handler := newTestHandler(&fakeCaller{})
	body := `{"username":"alice","password":"secret123"}`
	limited := false
	for i := 0; i < 40; i++ {
		rec := httptest.NewRecorder()
		req := httptest.NewRequest(http.MethodPost, "/api/login", strings.NewReader(body))
		req.RemoteAddr = "203.0.113.9:12345"
		handler.ServeHTTP(rec, req)
		if rec.Code == http.StatusTooManyRequests {
			limited = true
			break
		}
	}
	if !limited {
		t.Fatal("repeated login attempts from one IP should be rate limited with 429")
	}

	// 另一个 IP 不受影响（限流维度按 IP 隔离）
	rec := httptest.NewRecorder()
	req := httptest.NewRequest(http.MethodPost, "/api/login",
		strings.NewReader(`{"username":"bob","password":"secret123"}`))
	req.RemoteAddr = "203.0.113.10:12345"
	handler.ServeHTTP(rec, req)
	if rec.Code == http.StatusTooManyRequests {
		t.Fatal("different IP must not inherit another IP's limit")
	}
}

func TestHTTPRegisterRateLimited(t *testing.T) {
	handler := newTestHandler(&fakeCaller{})
	body := `{"username":"alice","password":"secret123"}`
	limited := false
	for i := 0; i < 20; i++ {
		rec := httptest.NewRecorder()
		req := httptest.NewRequest(http.MethodPost, "/api/register", strings.NewReader(body))
		req.RemoteAddr = "198.51.100.7:5555"
		handler.ServeHTTP(rec, req)
		if rec.Code == http.StatusTooManyRequests {
			limited = true
			break
		}
	}
	if !limited {
		t.Fatal("repeated register attempts from one IP should be rate limited with 429")
	}
}

func TestValidCredentialsMatchesCPPRules(t *testing.T) {
	cases := []struct {
		user, pass string
		ok         bool
	}{
		{"alice", "secret123", true},
		{"a_b", "12345678", true},
		{"ab", "secret123", false},
		{"alice!", "secret123", false},
		{"alice", "short", false},
		{"alice", strings.Repeat("x", 129), false},
		{"alice", "secret\x00123", false},
	}
	for _, c := range cases {
		if got := validCredentials(c.user, c.pass); got != c.ok {
			t.Errorf("validCredentials(%q,%q)=%v want %v", c.user, c.pass, got, c.ok)
		}
	}
}
