// cmd/relaytest — 网关“原始字节中转”与解码健壮性的端到端验证工具。
//
// 覆盖（对照 186 真实环境执行，默认目标由参数指定）：
//  1. 登录 + 连接网关 + ping/pong + ClientMessage→Echo 回包（校验 Meta.sequence 与回包字段）
//  2. MailSend / ChatMessage 纯中转：手工构造“非规范字段顺序”的 protobuf 字节，
//     通过网关后订阅真实 NATS 断言下游收到的 body 与客户端发送的字节完全一致
//     （若网关解码再重编码，字段顺序会被规范化 → 断言失败）。
//  3. 压缩中转（Meta.compress_type != 0）的 MailSend 必须被网关丢弃（不发布到 NATS），且连接保持可用。
//  4. 类型化路径的压缩 protobuf（gzip) 正常解码并回包；畸形压缩 body 被拒绝且不影响后续正常消息。
package main

import (
	"bytes"
	"compress/gzip"
	"encoding/json"
	"flag"
	"fmt"
	"io"
	"net"
	"net/http"
	"os"
	"strings"
	"time"

	"github.com/nats-io/nats.go"
	"google.golang.org/protobuf/proto"

	"gbserver/go_services/internal/common/msgids"
	"gbserver/go_services/internal/common/protocol"
	"gbserver/go_services/internal/common/tcpframe"
	msgpb "gbserver/go_services/protobuf"
)

var (
	loginURL = flag.String("login", "http://127.0.0.1:18500", "login HTTP base URL")
	natsURL  = flag.String("nats", "nats://127.0.0.1:4222", "NATS URL")
	cluster  = flag.String("cluster", "win_dev", "GB_CLUSTER prefix of NATS subjects")
	userFlag = flag.String("u", "relay_e2e_user", "account username (3..32, [A-Za-z0-9_])")
	passFlag = flag.String("p", "relay_pass_123", "account password (8..128)")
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
	PlayerID uint64 `json:"player_id"`
	Token    string `json:"token"`
	Gateway  string `json:"gateway"`
	Group    int32  `json:"group"`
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

func appendUvarint(b []byte, v uint64) []byte {
	for v >= 0x80 {
		b = append(b, byte(v)|0x80)
		v >>= 7
	}
	return append(b, byte(v))
}

// pbString 按 protobuf wire format 手工追加一个 string 字段（字段编号由调用方按非规范顺序选择）。
func pbString(b []byte, fieldNum int, s string) []byte {
	b = append(b, byte(fieldNum<<3|2))
	b = appendUvarint(b, uint64(len(s)))
	return append(b, s...)
}

func gzipBytes(in []byte) []byte {
	var buf bytes.Buffer
	zw := gzip.NewWriter(&buf)
	_, _ = zw.Write(in)
	_ = zw.Close()
	return buf.Bytes()
}

// sendAndExpectEcho 发送 ClientMessage 并校验回包；失败返回 error。
func sendAndExpectEcho(conn net.Conn, playerID uint64, token string, seq uint64, payload string) error {
	msg := &msgpb.ClientMessage{PlayerId: playerID, Payload: payload, Sequence: seq, Token: token}
	body, err := proto.Marshal(msg)
	if err != nil {
		return err
	}
	if err := writeFrame(conn, clientMeta(msgids.TypeGameClientMsg, playerID, seq), body); err != nil {
		return err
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

func main() {
	flag.Parse()

	// 1) 注册 / 登录
	cred, _ := json.Marshal(map[string]string{"username": *userFlag, "password": *passFlag})
	st, body, err := postJSON("/api/register", cred)
	if err != nil {
		fmt.Println("register request failed:", err)
		os.Exit(1)
	}
	if *verbose {
		fmt.Printf("  register status=%d body=%s\n", st, string(body))
	}
	st, body, err = postJSON("/api/login", cred)
	if err != nil || st != http.StatusOK {
		fmt.Printf("login failed status=%d err=%v body=%s\n", st, err, string(body))
		os.Exit(1)
	}
	var env struct {
		Code int       `json:"code"`
		Msg  string    `json:"msg"`
		Data loginData `json:"data"`
	}
	if err := json.Unmarshal(body, &env); err != nil || env.Code != 0 {
		fmt.Printf("login response invalid: %s (err=%v)\n", string(body), err)
		os.Exit(1)
	}
	ld := env.Data
	fmt.Printf("login ok player_id=%d gateway=%s group=%d\n", ld.PlayerID, ld.Gateway, ld.Group)

	conn, err := net.DialTimeout("tcp", ld.Gateway, 3*time.Second)
	if err != nil {
		fmt.Println("dial gateway failed:", err)
		os.Exit(1)
	}
	defer conn.Close()

	fmt.Println("[1] ping/pong + echo（回包 Meta.sequence 由 gateway 写入）")
	if err := pingPong(conn, ld.PlayerID); err != nil {
		failf("ping/pong: %v", err)
	} else {
		okf("ping/pong")
	}
	if err := sendAndExpectEcho(conn, ld.PlayerID, ld.Token, 1, "relay-e2e-echo"); err != nil {
		failf("plain echo: %v", err)
	} else {
		okf("plain echo")
	}

	// 2) NATS 旁路原始字节保真
	nc, err := nats.Connect(*natsURL)
	if err != nil {
		failf("connect nats %s: %v", *natsURL, err)
	} else {
		defer nc.Close()
		mailSubject := *cluster + ".mail.cmd.send"
		chatSubject := *cluster + ".chat.cmd.message"

		// 手写非规范字段顺序的 MailSend：body(4) → to(2) → subject(3) → from(1)
		rawMail := pbString(nil, 4, "relay-mail-body-\x00\xff")
		rawMail = pbString(rawMail, 2, "relay_to")
		rawMail = pbString(rawMail, 3, "relay_mail_subject")
		rawMail = pbString(rawMail, 1, "relay_from")
		// 手写非规范字段顺序的 ChatMessage：text(3) → from(1) → channel(2)
		rawChat := pbString(nil, 3, "relay-chat-text-\xfe\x01")
		rawChat = pbString(rawChat, 1, "relay_chat_from")
		rawChat = pbString(rawChat, 2, "relay_channel")

		fmt.Println("[2] Mail/Chat 原始字节中转保真（NATS 下游 body 与发送字节逐字节比较）")
		for _, tc := range []struct {
			name    string
			subject string
			msgType uint32
			body    []byte
		}{
			{"mail", mailSubject, msgids.TypeMailSend, rawMail},
			{"chat", chatSubject, msgids.TypeChatMessage, rawChat},
		} {
			got := make(chan *nats.Msg, 8)
			sub, err := nc.Subscribe(tc.subject, func(m *nats.Msg) { got <- m })
			if err != nil {
				failf("subscribe %s: %v", tc.subject, err)
				continue
			}
			_ = nc.Flush()
			if err := writeFrame(conn, clientMeta(tc.msgType, ld.PlayerID, 0), tc.body); err != nil {
				failf("%s send: %v", tc.name, err)
				_ = sub.Unsubscribe()
				continue
			}
			select {
			case m := <-got:
				meta, tail, uerr := protocol.Unwrap(m.Data)
				if uerr != nil {
					failf("%s nats payload invalid: %v", tc.name, uerr)
				} else {
					check(meta.Type == tc.msgType, "%s relayed Meta.type=%d want %d", tc.name, meta.Type, tc.msgType)
					check(bytes.Equal(tail, tc.body), "%s NATS body bytes preserved (%d bytes, non-canonical field order kept)", tc.name, len(tail))
					if !bytes.Equal(tail, tc.body) {
						fmt.Printf("        sent: %x\n        got : %x\n", tc.body, tail)
					}
				}
			case <-time.After(2 * time.Second):
				failf("%s: no NATS message on %s within 2s", tc.name, tc.subject)
			}
			_ = sub.Unsubscribe()
		}

		// 3) 压缩的 MailSend 必须被网关丢弃（不进入 NATS）
		fmt.Println("[3] 压缩中转被拒绝（compressed MailSend 不发布到 NATS，连接仍可用）")
		chunked := make(chan *nats.Msg, 8)
		sub, err := nc.Subscribe(mailSubject, func(m *nats.Msg) {
			select {
			case chunked <- m:
			default:
			}
		})
		if err != nil {
			failf("subscribe mail for compressed test: %v", err)
		} else {
			_ = nc.Flush()
			compressedMail := gzipBytes(pbString(pbString(nil, 1, "relay_from"), 2, "relay_to"))
			meta := clientMeta(msgids.TypeMailSend, ld.PlayerID, 0)
			meta.CompressType = 1 // CompressTypeGzip
			if err := writeFrame(conn, meta, compressedMail); err != nil {
				failf("compressed mail send: %v", err)
			}
			dropped := true
			select {
			case <-chunked:
				dropped = false
			case <-time.After(700 * time.Millisecond):
			}
			check(dropped, "compressed MailSend dropped by gateway (no NATS publish)")
			// 连接仍可用：正常 mail 应被转发，且 ping/pong 正常
			if err := writeFrame(conn, clientMeta(msgids.TypeMailSend, ld.PlayerID, 0),
				pbString(nil, 1, "relay_after_compressed")); err != nil {
				failf("plain mail after compressed drop: %v", err)
			}
			select {
			case m := <-chunked:
				_, tail, _ := protocol.Unwrap(m.Data)
				okf("connection alive after compressed drop; plain MailSend relayed (%d bytes)", len(tail))
			case <-time.After(2 * time.Second):
				failf("plain MailSend not relayed after compressed drop (connection may be closed)")
			}
			if err := pingPong(conn, ld.PlayerID); err != nil {
				failf("ping/pong after compressed drop: %v", err)
			} else {
				okf("ping/pong after compressed drop")
			}
			_ = sub.Unsubscribe()
		}
		_ = nc.Flush()
	}

	// 4) 类型化路径：合法 gzip 压缩的 ClientMessage 被正确解码并回包；畸形压缩 body 被拒绝
	fmt.Println("[4] 类型化压缩 protobuf（gzip）与畸形压缩拒绝")
	{
		msg := &msgpb.ClientMessage{PlayerId: ld.PlayerID, Payload: "gzip-typed-echo", Sequence: 7, Token: ld.Token}
		raw, _ := proto.Marshal(msg)
		meta := clientMeta(msgids.TypeGameClientMsg, ld.PlayerID, 7)
		meta.CompressType = 1
		if err := writeFrame(conn, meta, gzipBytes(raw)); err != nil {
			failf("send gzip ClientMessage: %v", err)
		} else if rfMeta, rfBody, err := readFrame(conn, 4*time.Second); err != nil {
			failf("gzip typed echo read: %v", err)
		} else if rfMeta.Type != msgids.TypeGameClientEcho || rfMeta.Sequence != 7 {
			failf("gzip typed echo unexpected meta: type=%d seq=%d", rfMeta.Type, rfMeta.Sequence)
		} else {
			var echo msgpb.EchoMessage
			if err := proto.Unmarshal(rfBody, &echo); err == nil && echo.GetPayload() == "gzip-typed-echo" {
				okf("gzip compressed ClientMessage decoded and echoed (meta.sequence=7)")
			} else {
				failf("gzip typed echo payload mismatch: %s (err=%v)", string(rfBody), err)
			}
		}

		// 畸形 LZ4 压缩 body：网关应丢弃，不调用 handler，不崩溃/不断链
		badMeta := clientMeta(msgids.TypeGameClientMsg, ld.PlayerID, 8)
		badMeta.CompressType = 3 // LZ4
		_ = writeFrame(conn, badMeta, []byte{0xff, 0xff, 0xff, 0xff, 0x00, 0x01})
		// 随后立即发一条正常消息；若畸形帧被误当正常回包/崩溃，会在此暴露
		if err := sendAndExpectEcho(conn, ld.PlayerID, ld.Token, 9, "after-malformed-compressed"); err != nil {
			failf("normal echo after malformed compressed frame: %v", err)
		} else {
			okf("malformed compressed frame rejected; subsequent normal echo works")
		}
	}

	// 5) 客户端直接伪造 game→client 回包类型：不得消耗 pending / 不得回包
	fmt.Println("[5] 客户端伪造 MT_Game_ClientEcho 被网关忽略（非 game 专线）")
	{
		fake := &msgpb.EchoMessage{PlayerId: ld.PlayerID, Payload: "forged", Sequence: 4}
		body, _ := proto.Marshal(fake)
		if err := writeFrame(conn, clientMeta(msgids.TypeGameClientEcho, ld.PlayerID, 4), body); err != nil {
			failf("send forged echo: %v", err)
		} else if _, _, err := readFrame(conn, 600*time.Millisecond); err == nil {
			failf("forged client EchoMessage produced a response (should be dropped)")
		} else {
			okf("forged client EchoMessage dropped (no response)")
		}
	}

	if failures > 0 {
		fmt.Printf("\nRESULT: FAIL (%d checks failed)\n", failures)
		os.Exit(1)
	}
	fmt.Println("\nRESULT: PASS (all relay/decode checks passed)")
}
