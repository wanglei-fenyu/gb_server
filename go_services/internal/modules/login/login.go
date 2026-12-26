// Package login 提供面向客户端的 HTTP 登录入口：
// 校验用户名/密码并返回客户端应连接的网关地址。
//
// 凭据校验由 C++ db_server 的 POST /api/login 完成（PG Argon2id + Redis gateway:<username>），
// 本模块负责参数校验、转发与响应透传，不接触数据库，也不把请求体（含密码）写入日志。
package login

import (
	"bytes"
	"encoding/json"
	"errors"
	"io"
	"log/slog"
	"net/http"
	"strings"

	"gbserver/go_services/internal/common/httpapi"
	"gbserver/go_services/internal/common/module"
)

const (
	maxBodyBytes   = 8192
	maxUsernameLen = 64
	maxPasswordLen = 256
	upstreamPath   = "/api/login"
)

// Module 是登录业务模块。
type Module struct {
	log    *slog.Logger
	client *http.Client
	dbAddr string
}

// New 返回模块工厂，供 cmd/login 的 lifecycle.Run 使用。
func New() module.Module { return &Module{} }

func (m *Module) Name() string { return "login" }

// Init 注册 POST /api/login，并解析 C++ db_server 上游地址。
func (m *Module) Init(deps module.Deps) error {
	addr := strings.TrimRight(strings.TrimSpace(deps.Config.DBHTTPAddr), "/")
	if addr == "" {
		return errors.New("login: 缺少 C++ db_server HTTP 地址（设置 GB_LOGIN_DB_HTTP_ADDR，或在 config.yml 中声明 db 的 http 端点）")
	}
	m.log = deps.Log
	m.dbAddr = addr
	m.client = &http.Client{Timeout: deps.Config.RequestTimeout}
	deps.HTTP.Mux().HandleFunc("POST " + upstreamPath, m.handleLogin)
	return nil
}

type credentials struct {
	Username string `json:"username"`
	Password string `json:"password"`
}

// handleLogin 只接受 JSON 请求体（避免口令进入 query/访问日志），
// 校验通过后原样转发给 db_server，透传其状态码与响应体（含 gateway/token）。
func (m *Module) handleLogin(w http.ResponseWriter, r *http.Request) {
	body, err := io.ReadAll(http.MaxBytesReader(w, r.Body, maxBodyBytes))
	if err != nil {
		var maxErr *http.MaxBytesError
		if errors.As(err, &maxErr) {
			httpapi.WriteError(w, http.StatusRequestEntityTooLarge, "请求体过大")
			return
		}
		httpapi.WriteError(w, http.StatusBadRequest, "读取请求体失败")
		return
	}
	var cred credentials
	if err := json.Unmarshal(body, &cred); err != nil {
		httpapi.WriteError(w, http.StatusBadRequest, "invalid request")
		return
	}
	if cred.Username == "" || cred.Password == "" ||
		len(cred.Username) > maxUsernameLen || len(cred.Password) > maxPasswordLen {
		httpapi.WriteError(w, http.StatusUnauthorized, "invalid credentials")
		return
	}

	upReq, err := http.NewRequestWithContext(r.Context(), http.MethodPost, m.dbAddr+upstreamPath, bytes.NewReader(body))
	if err != nil {
		m.log.Error("构造登录上游请求失败", "err", err, "remote", r.RemoteAddr)
		httpapi.WriteError(w, http.StatusBadGateway, "auth service unavailable")
		return
	}
	upReq.Header.Set("Content-Type", "application/json")

	upResp, err := m.client.Do(upReq)
	if err != nil {
		m.log.Warn("登录上游调用失败", "err", err, "remote", r.RemoteAddr)
		httpapi.WriteError(w, http.StatusBadGateway, "auth service unavailable")
		return
	}
	defer upResp.Body.Close()

	upBody, err := io.ReadAll(io.LimitReader(upResp.Body, maxBodyBytes+1))
	if err != nil || len(upBody) > maxBodyBytes {
		m.log.Warn("读取登录上游响应失败", "err", err, "status", upResp.StatusCode)
		httpapi.WriteError(w, http.StatusBadGateway, "auth service unavailable")
		return
	}

	if ct := upResp.Header.Get("Content-Type"); ct != "" {
		w.Header().Set("Content-Type", ct)
	}
	w.WriteHeader(upResp.StatusCode)
	_, _ = w.Write(upBody)
	m.log.Info("登录请求已转发",
		"status", upResp.StatusCode,
		"remote", r.RemoteAddr,
		"upstream", m.dbAddr,
	)
}
