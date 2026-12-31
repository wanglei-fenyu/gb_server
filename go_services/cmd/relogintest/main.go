// cmd/relogintest — 同账号重复登录（顶号）端到端验证工具。
//
// 验证目标（186 真实环境，默认参数指向本机转发/可 -login 指定）：
//  1. 第一次登录 + 连接 gateway + ping/pong + echo，旧会话工作正常；
//  2. 同账号第二次登录：token 变化、epoch 递增（粘性重登也必须换代）；
//  3. 新会话连接 + ping/echo 正常；
//  4. 旧会话用旧 token 发业务消息不得得到 echo（game 按 token 拒绝）；
//  5. 旧会话会被 gateway 顶号/周期复核关闭（bounded 等待），且旧会话关闭产生的
//     离线通知不能把新会话误删（新会话随后仍能 ping/echo）；
//  6. 旧会话被关闭后一段时间内新会话持续可用。
package main

import (
	"bytes"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"net"
	"net/http"
	"os"
	"strings"
	"time"

	"google.golang.org/protobuf/proto"

	"gbserver/go_services/internal/common/msgids"
	"gbserver/go_services/internal/common/protocol"
	"gbserver/go_services/internal/common/tcpframe"
	msgpb "gbserver/go_services/protobuf"
)

var (
	loginURL = flag.String("login", "http://127.0.0.1:18500", "login HTTP base URL")
	userFlag = flag.String("u", "relogin_e2e_0001", "account username (3..32, [A-Za-z0-9_])")
	passFlag = flag.String("p", "relogin_pass_123", "account password (8..128)")
	waitFlag = flag.Duration("wait", 40*time.Second, "max time to wait for the old connection to be closed")
	verbose  = flag.Bool("v", false, "verbose logs")
)

var failures int

func okf(format string, args ...any) {
	fmt.Printf("  PASS  "+format+"\n", args...)
}

func failf(format string, args ...any) {
	failures++
	fmt.Printf("  FAIL  "+format+"\n", args...)
}

func check(cond bool, format string, args ...any) {
	if cond {
		okf(format, args...)
	} else {
		failf(format, args...)
	}
}

func postJSON(path string, body []byte) (int, []byte, error) {
	req, err := http.NewRequest(http.MethodPost, strings.TrimRight(*loginURL, "/")+path, bytes.NewReader(body))
	if err != nil {
		return 0, nil, err
	}
	req.Header.Set("Content-Type", "application/json")
	resp, err := (&http.Client{Timeout: 5 * time.Second}).Do(req)
	if err != nil {
		return 0, nil, err
	}
	defer resp.Body.Close()
	out, err := io.ReadAll(io.LimitReader(resp.Body, 64*1024))
	return resp.StatusCode, out, err
}

type loginData struct {
	PlayerID     uint64 `json:"player_id"`
	Token        string `json:"token"`
	Gateway      string `json:"gateway"`
	Group        int32  `json:"group"`
	GameInstance int32  `json:"game_instance"`
	Epoch        uint64 `json:"epoch"`
	ExpiresIn    int64  `json:"expires_in"`
}

func register() error {
	cred, _ := json.Marshal(map[string]string{"username": *userFlag, "password": *passFlag})
	st, body, err := postJSON("/api/register", cred)
	if err != nil {
		return err
	}
	if *verbose {
		fmt.Printf("  register status=%d body=%s\n", st, string(body))
	}
	if st == http.StatusOK || st == http.StatusConflict {
		return nil
	}
	return fmt.Errorf("register status=%d body=%s", st, string(body))
}

func login(tag string) (loginData, error) {
	cred, _ := json.Marshal(map[string]string{"username": *userFlag, "password": *passFlag})
	st, body, err := postJSON("/api/login", cred)
	if err != nil {
		return loginData{}, err
	}
	if st != http.StatusOK {
		return loginData{}, fmt.Errorf("%s login status=%d body=%s", tag, st, string(body))
	}
	var env struct {
		Code int       `json:"code"`
		Msg  string    `json:"msg"`
		Data loginData `json:"data"`
	}
	if err := json.Unmarshal(body, &env); err != nil || env.Code != 0 {
		return loginData{}, fmt.Errorf("%s login response invalid: %s (err=%v)", tag, string(body), err)
	}
	if env.Data.Token == "" || env.Data.Gateway == "" || env.Data.PlayerID == 0 {
		return loginData{}, fmt.Errorf("%s login data incomplete: %s", tag, string(body))
	}
	return env.Data, nil
}

func clientMeta(msgType uint32, playerID, sequence uint64) protocol.Meta {
	return protocol.Meta{Mode: protocol.ModeMsg, UserUniqueID: playerID, Type: msgType, Sequence: sequence}
}

func writeFrame(conn net.Conn, meta protocol.Meta, body []byte) error {
	if err := conn.SetWriteDeadline(time.Now().Add(3 * time.Second)); err != nil {
		return err
	}
	return tcpframe.WriteFrame(conn, meta, body)
}

func readFrame(conn net.Conn, timeout time.Duration) (protocol.Meta, []byte, error) {
	if err := conn.SetReadDeadline(time.Now().Add(timeout)); err != nil {
		return protocol.Meta{}, nil, err
	}
	return tcpframe.ReadFrame(conn)
}

func dial(gw string) (net.Conn, error) {
	return net.DialTimeout("tcp", gw, 3*time.Second)
}

func pingPong(conn net.Conn, playerID uint64) error {
	ping := &msgpb.Ping{TimestampMs: uint64(time.Now().UnixMilli())}
	body, err := proto.Marshal(ping)
	if err != nil {
		return err
	}
	if err := writeFrame(conn, clientMeta(msgids.TypeHeartbeatPing, playerID, 0), body); err != nil {
		return err
	}
	meta, resp, err := readFrame(conn, 3*time.Second)
	if err != nil {
		return err
	}
	if meta.Type != msgids.TypeHeartbeatPong {
		return fmt.Errorf("expected pong type=%d got %d", msgids.TypeHeartbeatPong, meta.Type)
	}
	var pong msgpb.Pong
	if err := proto.Unmarshal(resp, &pong); err != nil {
		return err
	}
	if pong.GetTimestampMs() != ping.GetTimestampMs() {
		return fmt.Errorf("pong timestamp mismatch")
	}
	return nil
}

func sendEcho(conn net.Conn, playerID uint64, token string, seq uint64, payload string) error {
	msg := &msgpb.ClientMessage{PlayerId: playerID, Payload: payload, Sequence: seq, Token: token}
	body, err := proto.Marshal(msg)
	if err != nil {
		return err
	}
	return writeFrame(conn, clientMeta(msgids.TypeGameClientMsg, playerID, seq), body)
}

func expectEcho(conn net.Conn, playerID uint64, token string, seq uint64, payload string) error {
	if err := sendEcho(conn, playerID, token, seq, payload); err != nil {
		return fmt.Errorf("send echo: %w", err)
	}
	meta, resp, err := readFrame(conn, 4*time.Second)
	if err != nil {
		return fmt.Errorf("read echo: %w", err)
	}
	if meta.Type != msgids.TypeGameClientEcho {
		return fmt.Errorf("expected echo type=%d got %d", msgids.TypeGameClientEcho, meta.Type)
	}
	if meta.Sequence != seq {
		return fmt.Errorf("echo meta.sequence=%d want %d", meta.Sequence, seq)
	}
	var echo msgpb.EchoMessage
	if err := proto.Unmarshal(resp, &echo); err != nil {
		return fmt.Errorf("unmarshal echo: %w", err)
	}
	if echo.GetPlayerId() != playerID || echo.GetSequence() != seq || echo.GetPayload() != payload {
		return fmt.Errorf("echo mismatch pid=%d seq=%d payload=%q", echo.GetPlayerId(), echo.GetSequence(), echo.GetPayload())
	}
	return nil
}

func isTimeout(err error) bool {
	var ne net.Error
	if errors.As(err, &ne) && ne.Timeout() {
		return true
	}
	// tcpframe 用 %v 包装底层读错误（保留 ErrShortFrame 但丢失 net.Error 类型），
	// 这里按读超时文本兜底识别：超时只代表“暂时没回包”，不代表连接已关闭。
	return strings.Contains(err.Error(), "i/o timeout")
}

func connClosed(err error) bool {
	if err == nil {
		return false
	}
	if isTimeout(err) {
		return false
	}
	// EOF / reset / broken pipe 等读写错误：连接已不可用
	return true
}

func main() {
	flag.Parse()
	fmt.Printf("relogintest: login=%s user=%s wait=%s\n", *loginURL, *userFlag, *waitFlag)

	if err := register(); err != nil {
		fmt.Println("register failed:", err)
		os.Exit(1)
	}

	fmt.Println("[1] 第一次登录 + 旧会话建立")
	first, err := login("first")
	if err != nil {
		fmt.Println("first login failed:", err)
		os.Exit(1)
	}
	fmt.Printf("  player_id=%d epoch=%d gateway=%s game_instance=%d\n",
		first.PlayerID, first.Epoch, first.Gateway, first.GameInstance)

	conn1, err := dial(first.Gateway)
	if err != nil {
		fmt.Println("dial gateway (session 1) failed:", err)
		os.Exit(1)
	}
	defer conn1.Close()
	if err := pingPong(conn1, first.PlayerID); err != nil {
		failf("session1 ping/pong: %v", err)
	} else {
		okf("session1 ping/pong")
	}
	if err := expectEcho(conn1, first.PlayerID, first.Token, 1, "session1-before-relogin"); err != nil {
		failf("session1 echo: %v", err)
	} else {
		okf("session1 echo before relogin")
	}

	fmt.Println("[2] 同账号第二次登录：必须换 token 且 epoch 递增")
	second, err := login("second")
	if err != nil {
		fmt.Println("second login failed:", err)
		os.Exit(1)
	}
	fmt.Printf("  player_id=%d epoch=%d gateway=%s game_instance=%d\n",
		second.PlayerID, second.Epoch, second.Gateway, second.GameInstance)
	check(second.PlayerID == first.PlayerID, "same player_id across logins (%d)", second.PlayerID)
	check(second.Token != first.Token, "relogin issued a new token")
	check(second.Epoch > first.Epoch, "relogin bumped epoch (%d -> %d)", first.Epoch, second.Epoch)

	fmt.Println("[3] 新会话建立并可用")
	conn2, err := dial(second.Gateway)
	if err != nil {
		fmt.Println("dial gateway (session 2) failed:", err)
		os.Exit(1)
	}
	defer conn2.Close()
	if err := pingPong(conn2, second.PlayerID); err != nil {
		failf("session2 ping/pong: %v", err)
	} else {
		okf("session2 ping/pong")
	}
	if err := expectEcho(conn2, second.PlayerID, second.Token, 2, "session2-after-relogin"); err != nil {
		failf("session2 echo: %v", err)
	} else {
		okf("session2 echo")
	}

	fmt.Println("[4] 旧会话拿旧 token 发业务消息：必须被 game 拒绝（不得有 echo 回包）")
	oldPayload := fmt.Sprintf("stale-token-%d", time.Now().UnixNano())
	oldErr := sendEcho(conn1, first.PlayerID, first.Token, 101, oldPayload)
	if oldErr != nil {
		connClosed(oldErr)
		okf("old session already closed before stale-token probe (%v)", oldErr)
	} else {
		meta, resp, rerr := readFrame(conn1, 1500*time.Millisecond)
		switch {
		case rerr != nil && isTimeout(rerr):
			okf("old-token message produced no echo (dropped by game)")
		case rerr != nil && connClosed(rerr):
			okf("old session closed while waiting for stale-token echo (%v)", rerr)
		case rerr == nil:
			// 有回包：确认不是带旧 payload 的成功 echo（理论上不应出现）
			var echo msgpb.EchoMessage
			_ = proto.Unmarshal(resp, &echo)
			if meta.Type == msgids.TypeGameClientEcho && echo.GetPayload() == oldPayload {
				failf("old-token message was echoed as success (type=%d seq=%d)", meta.Type, meta.Sequence)
			} else {
				okf("old-token message got non-success response type=%d", meta.Type)
			}
		default:
			failf("old-token probe unexpected error: %v", rerr)
		}
	}

	fmt.Println("[5] 等待旧会话被顶号/周期复核关闭")
	deadline := time.Now().Add(*waitFlag)
	closed := false
	conn2Alive := true
	for time.Now().Before(deadline) {
		time.Sleep(2 * time.Second)
		// 保持新会话活跃：避免它因空闲超时被关，干扰“旧会话关闭不影响新会话”的判断。
		if conn2Alive {
			if err := pingPong(conn2, second.PlayerID); err != nil {
				conn2Alive = false
				failf("session2 ping/pong while waiting for old session close: %v", err)
			}
		}
		if err := pingPong(conn1, first.PlayerID); err != nil {
			if connClosed(err) {
				okf("old session closed by gateway: %v", err)
				closed = true
				break
			}
			// 读超时：网关仍回应 ping（连接还在，继续等下一次复核）
			if *verbose {
				fmt.Printf("  old session still alive (%v), waiting...\n", err)
			}
		}
	}
	if !closed {
		failf("old session still accepted ping after %s (expected close by kick/re-verify)", *waitFlag)
		// 尝试主动关闭，避免影响新会话验证
		_ = conn1.Close()
	}

	fmt.Println("[6] 旧会话关闭后，新会话必须仍然可用（旧会话离线通知不得误删新会话）")
	time.Sleep(1 * time.Second)
	if err := pingPong(conn2, second.PlayerID); err != nil {
		failf("session2 ping/pong after old session close: %v", err)
	} else {
		okf("session2 ping/pong after old session close")
	}
	if err := expectEcho(conn2, second.PlayerID, second.Token, 3, "session2-after-old-close"); err != nil {
		failf("session2 echo after old session close: %v", err)
	} else {
		okf("session2 echo after old session close")
	}
	// 再等一轮，确认旧会话离线通知/route.del 已到达且不影响新会话
	time.Sleep(2 * time.Second)
	if err := expectEcho(conn2, second.PlayerID, second.Token, 4, "session2-still-alive"); err != nil {
		failf("session2 echo 2s after old close: %v", err)
	} else {
		okf("session2 echo 2s after old close")
	}

	if failures > 0 {
		fmt.Printf("RESULT: FAIL (%d check(s) failed)\n", failures)
		os.Exit(1)
	}
	fmt.Println("RESULT: PASS")
}
