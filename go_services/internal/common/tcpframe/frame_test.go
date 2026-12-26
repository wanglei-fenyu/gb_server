package tcpframe

import (
	"bytes"
	"encoding/binary"
	"errors"
	"testing"

	"gbserver/go_services/internal/common/protocol"
)

func TestEncodeReadFrameRoundTrip(t *testing.T) {
	meta := protocol.Meta{
		Mode:         protocol.ModeMsg,
		UserUniqueID: 1001,
		Type:         40001,
		Sequence:     66,
	}
	body := []byte("hello-proto-body")
	frame, err := Encode(meta, body)
	if err != nil {
		t.Fatal(err)
	}
	if len(frame) != HeaderSize+protocol.MetaSize+len(body) {
		t.Fatalf("帧长度 = %d", len(frame))
	}
	if binary.LittleEndian.Uint32(frame[0:4]) != Magic {
		t.Fatal("魔数错误")
	}

	gotMeta, gotBody, err := ReadFrame(bytes.NewReader(frame))
	if err != nil {
		t.Fatal(err)
	}
	if gotMeta != meta {
		t.Fatalf("Meta = %+v, want %+v", gotMeta, meta)
	}
	if !bytes.Equal(gotBody, body) {
		t.Fatalf("body = %q, want %q", gotBody, body)
	}
}

func TestDecodeHeaderValidation(t *testing.T) {
	good := Header{Magic: Magic, MetaSize: protocol.MetaSize, DataSize: 4, MessageSize: protocol.MetaSize + 4}
	if err := good.Validate(); err != nil {
		t.Fatalf("合法头被拒绝: %v", err)
	}
	cases := []struct {
		name string
		h    Header
		want error
	}{
		{"bad magic", Header{Magic: 1, MetaSize: 30, DataSize: 4, MessageSize: 34}, ErrBadMagic},
		{"negative meta", Header{Magic: Magic, MetaSize: -1, DataSize: 4, MessageSize: 34}, ErrBadSize},
		{"zero message", Header{Magic: Magic, MetaSize: 30, DataSize: 0, MessageSize: 0}, ErrBadSize},
		{"size mismatch", Header{Magic: Magic, MetaSize: 30, DataSize: 4, MessageSize: 35}, ErrSizeMismatch},
		{"too large", Header{Magic: Magic, MetaSize: 30, DataSize: MaxMessageSize, MessageSize: MaxMessageSize + 30}, ErrTooLarge},
		{"meta too large", Header{Magic: Magic, MetaSize: MaxMetaSize + 1, DataSize: 1, MessageSize: MaxMetaSize + 2}, ErrTooLarge},
		{"meta not 30", Header{Magic: Magic, MetaSize: 20, DataSize: 4, MessageSize: 24}, ErrMetaSize},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			if err := tc.h.Validate(); !errors.Is(err, tc.want) {
				t.Fatalf("Validate = %v, want %v", err, tc.want)
			}
		})
	}
}

func TestWriteFrameAndShortFrame(t *testing.T) {
	var buf bytes.Buffer
	meta := protocol.Meta{Mode: protocol.ModeMsg, Type: 40002}
	if err := WriteFrame(&buf, meta, []byte("x")); err != nil {
		t.Fatal(err)
	}
	if _, _, err := ReadFrame(&buf); err != nil {
		t.Fatal(err)
	}
	for _, short := range [][]byte{nil, make([]byte, 5)} {
		if _, _, err := ReadFrame(bytes.NewReader(short)); !errors.Is(err, ErrShortFrame) {
			t.Fatalf("短帧应返回 ErrShortFrame，得到 %v", err)
		}
	}
	// 头部字节齐全但内容非法时，应报告具体校验错误而非短帧
	if _, _, err := ReadFrame(bytes.NewReader(make([]byte, HeaderSize))); !errors.Is(err, ErrBadMagic) {
		t.Fatalf("非法魔数应返回 ErrBadMagic，得到 %v", err)
	}
}

func TestEncodeTooLarge(t *testing.T) {
	if _, err := Encode(protocol.Meta{}, make([]byte, MaxMessageSize)); !errors.Is(err, ErrTooLarge) {
		t.Fatalf("超大帧应被拒绝，得到 %v", err)
	}
}
