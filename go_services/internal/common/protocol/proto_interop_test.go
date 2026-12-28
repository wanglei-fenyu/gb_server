package protocol_test

import (
	"testing"

	"gbserver/go_services/internal/common/protocol"
	msgpb "gbserver/go_services/protobuf"
	"google.golang.org/protobuf/proto"
)

// TestProtobufBodyOverMeta 验证 go_services/protobuf 的生成物可以作为 Meta 之后的
// 消息体使用：与 C++ 侧按同一份 resource/proto/*.proto 契约互通。
func TestProtobufBodyOverMeta(t *testing.T) {
	want := &msgpb.TestMsg{
		Msg:    "hello from C++/Lua",
		Index:  42,
		Person: []string{"alice", "bob"},
	}
	body, err := proto.Marshal(want)
	if err != nil {
		t.Fatalf("proto.Marshal: %v", err)
	}

	meta := protocol.Meta{Mode: protocol.ModeRequest, Type: 1001, Sequence: 7}
	wire := protocol.Wrap(meta, body)
	gotMeta, gotBody, err := protocol.Unwrap(wire)
	if err != nil {
		t.Fatalf("Unwrap: %v", err)
	}
	if gotMeta != meta {
		t.Errorf("Meta 不一致: got %+v, want %+v", gotMeta, meta)
	}

	var got msgpb.TestMsg
	if err := proto.Unmarshal(gotBody, &got); err != nil {
		t.Fatalf("proto.Unmarshal: %v", err)
	}
	if got.GetMsg() != want.GetMsg() || got.GetIndex() != want.GetIndex() {
		t.Errorf("字段不一致: got %+v, want %+v", &got, want)
	}
	if len(got.GetPerson()) != 2 || got.GetPerson()[0] != "alice" || got.GetPerson()[1] != "bob" {
		t.Errorf("repeated 字段不一致: %v", got.GetPerson())
	}
}
