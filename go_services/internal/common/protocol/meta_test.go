package protocol

import (
	"encoding/binary"
	"errors"
	"testing"
)

func TestMetaSizeMatchesCpp(t *testing.T) {
	// C++ gb::Meta (#pragma pack(1)): 1 + 8 + 4 + 1 + 8 + 8 = 30 字节
	if MetaSize != 30 {
		t.Fatalf("MetaSize = %d, want 30", MetaSize)
	}
}

func TestMetaEncodeLayout(t *testing.T) {
	m := Meta{
		Mode:         ModeRequest,
		UserUniqueID: 0x0102030405060708,
		Type:         0xA1B2C3D4,
		CompressType: 3,
		Method:       0x1112131415161718,
		Sequence:     0x2122232425262728,
	}
	b := m.MarshalBinary()
	if len(b) != MetaSize {
		t.Fatalf("len = %d, want %d", len(b), MetaSize)
	}
	if b[0] != ModeRequest {
		t.Errorf("mode offset 0 = %#x, want %#x", b[0], ModeRequest)
	}
	if got := binary.LittleEndian.Uint64(b[1:9]); got != m.UserUniqueID {
		t.Errorf("user_unique_id offset 1 = %#x, want %#x", got, m.UserUniqueID)
	}
	if got := binary.LittleEndian.Uint32(b[9:13]); got != m.Type {
		t.Errorf("type offset 9 = %#x, want %#x", got, m.Type)
	}
	if b[13] != 3 {
		t.Errorf("compress_type offset 13 = %#x, want 3", b[13])
	}
	if got := binary.LittleEndian.Uint64(b[14:22]); got != m.Method {
		t.Errorf("method offset 14 = %#x, want %#x", got, m.Method)
	}
	if got := binary.LittleEndian.Uint64(b[22:30]); got != m.Sequence {
		t.Errorf("sequence offset 22 = %#x, want %#x", got, m.Sequence)
	}
}

func TestWrapUnwrapRoundTrip(t *testing.T) {
	meta := Meta{Mode: ModeRequest, UserUniqueID: 42, Type: 7, CompressType: -1, Method: 99, Sequence: 1234}
	body := []byte(`{"hello":"world"}`)

	payload := Wrap(meta, body)
	if len(payload) != MetaSize+len(body) {
		t.Fatalf("len(payload) = %d, want %d", len(payload), MetaSize+len(body))
	}

	gotMeta, gotBody, err := Unwrap(payload)
	if err != nil {
		t.Fatalf("Unwrap: %v", err)
	}
	if gotMeta != meta {
		t.Errorf("meta = %+v, want %+v", gotMeta, meta)
	}
	if string(gotBody) != string(body) {
		t.Errorf("body = %q, want %q", gotBody, body)
	}
}

func TestWrapEmptyBody(t *testing.T) {
	payload := Wrap(Meta{Mode: ModeMsg}, nil)
	if len(payload) != MetaSize {
		t.Fatalf("len(payload) = %d, want %d", len(payload), MetaSize)
	}
	_, body, err := Unwrap(payload)
	if err != nil {
		t.Fatalf("Unwrap: %v", err)
	}
	if len(body) != 0 {
		t.Errorf("body len = %d, want 0", len(body))
	}
}

func TestUnwrapShortPayload(t *testing.T) {
	for _, n := range []int{0, 1, MetaSize - 1} {
		if _, _, err := Unwrap(make([]byte, n)); !errors.Is(err, ErrShortPayload) {
			t.Errorf("len=%d: err = %v, want ErrShortPayload", n, err)
		}
	}
}

func TestReplyMeta(t *testing.T) {
	req := Meta{Mode: ModeRequest, UserUniqueID: 5, Type: 6, CompressType: 2, Method: 7, Sequence: 8}
	rep := ReplyMeta(req)
	want := Meta{Mode: ModeResponse, UserUniqueID: 5, Type: 6, CompressType: 0, Method: 7, Sequence: 8}
	if rep != want {
		t.Errorf("ReplyMeta = %+v, want %+v", rep, want)
	}
}
