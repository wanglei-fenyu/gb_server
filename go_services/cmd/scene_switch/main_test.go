package main

import (
	"strings"
	"testing"

	"google.golang.org/protobuf/proto"

	pb "gbserver/go_services/protobuf"
)

func TestBuildRequest(t *testing.T) {
	cases := []struct {
		name     string
		instance int
		player   uint64
		slice    uint64
		op       string
		wantSubj string
		wantOp   uint32
	}{
		{"定向到实例2进入", 2, 1001, 9002, "enter", "gb.scene.switch.2", opEnter},
		{"定向到实例1离开", 1, 1001, 9001, "leave", "gb.scene.switch.1", opLeave},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			subject, body, err := buildRequest(tc.instance, tc.player, tc.slice, tc.op, 77)
			if err != nil {
				t.Fatalf("buildRequest err=%v", err)
			}
			if subject != tc.wantSubj {
				t.Errorf("subject=%q, want %q", subject, tc.wantSubj)
			}
			var msg pb.SceneClientMessage
			if err := proto.Unmarshal(body, &msg); err != nil {
				t.Fatalf("Unmarshal err=%v", err)
			}
			if msg.GetPlayerId() != tc.player || msg.GetSceneId() != tc.slice ||
				msg.GetOp() != tc.wantOp || msg.GetSequence() != 77 {
				t.Errorf("body=%+v", &msg)
			}
		})
	}
}

func TestBuildRequestRejectsBadInput(t *testing.T) {
	for _, tc := range []struct {
		name                 string
		instance             int
		player, slice        uint64
		op                   string
	}{
		{"实例号0", 0, 1, 2, "enter"},
		{"实例号101", 101, 1, 2, "enter"},
		{"玩家0", 1, 0, 2, "enter"},
		{"enter缺片", 1, 1, 0, "enter"},
		{"未知op", 1, 1, 2, "jump"},
	} {
		t.Run(tc.name, func(t *testing.T) {
			if _, _, err := buildRequest(tc.instance, tc.player, tc.slice, tc.op, 1); err == nil {
				t.Error("应返回错误")
			}
		})
	}
}

func TestNatsURLFlagWins(t *testing.T) {
	if got := natsURL("nats://10.0.0.1:4222"); got != "nats://10.0.0.1:4222" {
		t.Errorf("natsURL=%q", got)
	}
	got := natsURL("")
	if !strings.HasPrefix(got, "nats://") {
		t.Errorf("默认地址非法: %q", got)
	}
}
