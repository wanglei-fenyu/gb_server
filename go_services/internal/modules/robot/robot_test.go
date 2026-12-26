// ============================================================================
// robot 单测：HTTP 与 TCP 全部注入内存 fake（net.Pipe），覆盖注册/登录/ping-pong/
// echo 全链路，不需要真实服务。
// ============================================================================
package robot

import (
	"context"
	"encoding/json"
	"io"
	"log/slog"
	"net"
	"net/http"
	"strings"
	"testing"
	"time"

	"gbserver/go_services/internal/common/msgids"
	"gbserver/go_services/internal/common/protocol"
	"gbserver/go_services/internal/common/tcpframe"
	msgpb "gbserver/go_services/protobuf"
	"google.golang.org/protobuf/proto"
)

func testLogger() *slog.Logger {
	return slog.New(slog.NewTextHandler(io.Discard, nil))
}

func httpReply(status int, body string) *http.Response {
	return &http.Response{
		StatusCode: status,
		Body:       io.NopCloser(strings.NewReader(body)),
		Header:     make(http.Header),
	}
}

// fakeHTTP 校验注册/登录请求体，并返回预置响应。
func fakeHTTP(t *testing.T, loginBody string, seen *[]string) func(*http.Request) (*http.Response, error) {
	return func(r *http.Request) (*http.Response, error) {
		*seen = append(*seen, r.URL.Path)
		var cred map[string]string
		if err := json.NewDecoder(r.Body).Decode(&cred); err != nil {
			t.Fatalf("请求体解析失败: %v", err)
		}
		if cred["username"] != "alice" || cred["password"] != "secret" {
			t.Fatalf("凭据错误: %+v", cred)
		}
		if strings.HasSuffix(r.URL.Path, "/api/register") {
			return httpReply(http.StatusOK, `{"code":0,"msg":"ok","data":{"player_id":1001}}`), nil
		}
		return httpReply(http.StatusOK, loginBody), nil
	}
}

// fakeGate 模拟 gate：按收到的 type 回 pong 或 EchoMessage。
func fakeGate(t *testing.T, server net.Conn) {
	defer server.Close()
	for {
		meta, body, err := tcpframe.ReadFrame(server)
		if err != nil {
			return // 对端关闭
		}
		var out []byte
		var replyType uint32
		switch meta.Type {
		case msgids.TypeHeartbeatPing:
			var ping msgpb.Ping
			if err := proto.Unmarshal(body, &ping); err != nil {
				t.Error(err)
				return
			}
			out, err = proto.Marshal(&msgpb.Pong{TimestampMs: ping.GetTimestampMs()})
			replyType = msgids.TypeHeartbeatPong
		case msgids.TypeGameClientMsg:
			var cm msgpb.ClientMessage
			if err := proto.Unmarshal(body, &cm); err != nil {
				t.Error(err)
				return
			}
			out, err = proto.Marshal(&msgpb.EchoMessage{
				PlayerId: cm.GetPlayerId(), Payload: cm.GetPayload(), Sequence: cm.GetSequence(),
			})
			replyType = msgids.TypeGameClientEcho
		default:
			t.Errorf("未知消息 type=%d", meta.Type)
			return
		}
		if err != nil {
			t.Error(err)
			return
		}
		if err := tcpframe.WriteFrame(server, protocol.Meta{
			Mode: protocol.ModeMsg, UserUniqueID: meta.UserUniqueID,
			Type: replyType, Sequence: meta.Sequence,
		}, out); err != nil {
			return
		}
	}
}

func newFakeDial(t *testing.T) func(string, string, time.Duration) (net.Conn, error) {
	client, server := net.Pipe()
	go fakeGate(t, server)
	return func(_, _ string, _ time.Duration) (net.Conn, error) { return client, nil }
}

const okLoginBody = `{"code":0,"msg":"ok","data":{"player_id":1001,"token":"tk","gateway":"127.0.0.1:11401","group":1,"game_instance":1,"epoch":7,"expires_in":86400}}`

func TestRunFullChain(t *testing.T) {
	var seen []string
	res, err := Run(context.Background(), Options{
		LoginBaseURL: "http://127.0.0.1:18500/",
		Username:     "alice",
		Password:     "secret",
		Messages:     []string{"hello", "world"},
		Timeout:      2 * time.Second,
		Log:          testLogger(),
		HTTPDo:       fakeHTTP(t, okLoginBody, &seen),
		Dial:         newFakeDial(t),
	})
	if err != nil {
		t.Fatal(err)
	}
	if len(seen) != 2 || seen[0] != "/api/register" || seen[1] != "/api/login" {
		t.Fatalf("HTTP 调用序列异常: %+v", seen)
	}
	if res.PlayerID != 1001 || res.Gateway != "127.0.0.1:11401" || res.Group != 1 ||
		res.GameInstance != 1 || res.Epoch != 7 {
		t.Fatalf("登录数据错误: %+v", res)
	}
	if !res.PongReceived || len(res.Echoes) != 2 || res.Echoes[0] != "hello" || res.Echoes[1] != "world" {
		t.Fatalf("回包结果错误: %+v", res)
	}
}

func TestRunRegisterConflictContinues(t *testing.T) {
	client, server := net.Pipe()
	go fakeGate(t, server)
	var seen []string
	_, err := Run(context.Background(), Options{
		LoginBaseURL: "http://login",
		Username:     "alice",
		Password:     "secret",
		Messages:     []string{"x"},
		Log:          testLogger(),
		HTTPDo: func(r *http.Request) (*http.Response, error) {
			seen = append(seen, r.URL.Path)
			if strings.HasSuffix(r.URL.Path, "/api/register") {
				return httpReply(http.StatusConflict, `{"code":409,"msg":"username taken"}`), nil
			}
			return httpReply(http.StatusOK, okLoginBody), nil
		},
		Dial: func(_, _ string, _ time.Duration) (net.Conn, error) { return client, nil },
	})
	if err != nil {
		t.Fatal(err)
	}
	if len(seen) != 2 {
		t.Fatalf("注册冲突时仍应继续登录，实际调用 %+v", seen)
	}
}

func TestParseLoginResponse(t *testing.T) {
	d, err := ParseLoginResponse([]byte(okLoginBody))
	if err != nil || d.PlayerID != 1001 || d.Gateway != "127.0.0.1:11401" {
		t.Fatalf("ParseLoginResponse = %+v, %v", d, err)
	}
	cases := []string{
		`{`,
		`{"code":401,"msg":"invalid credentials"}`,
		`{"code":0,"msg":"ok","data":{}}`,
	}
	for _, body := range cases {
		if _, err := ParseLoginResponse([]byte(body)); err == nil {
			t.Errorf("应返回错误: %s", body)
		}
	}
}

func TestVerifyEcho(t *testing.T) {
	body, err := proto.Marshal(&msgpb.EchoMessage{PlayerId: 1001, Payload: "hi", Sequence: 3})
	if err != nil {
		t.Fatal(err)
	}
	meta := protocol.Meta{Mode: protocol.ModeMsg, Type: msgids.TypeGameClientEcho, UserUniqueID: 1001}
	if err := VerifyEcho(meta, body, 1001, 3, "hi"); err != nil {
		t.Fatal(err)
	}
	cases := []struct {
		name               string
		meta               protocol.Meta
		playerID, sequence uint64
		payload            string
	}{
		{"wrong type", protocol.Meta{Type: 40001}, 1001, 3, "hi"},
		{"wrong player", meta, 1002, 3, "hi"},
		{"wrong sequence", meta, 1001, 4, "hi"},
		{"wrong payload", meta, 1001, 3, "bye"},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			if err := VerifyEcho(tc.meta, body, tc.playerID, tc.sequence, tc.payload); err == nil {
				t.Fatal("期望校验失败")
			}
		})
	}
	if err := VerifyEcho(meta, []byte("not-proto"), 1001, 3, "hi"); err == nil {
		t.Fatal("非法 proto 应报错")
	}
}

func TestRunValidation(t *testing.T) {
	if _, err := Run(context.Background(), Options{}); err == nil {
		t.Fatal("缺少参数应报错")
	}
}
