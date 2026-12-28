// Package tcpframe 实现与 C++ gb::MessageStream 互通的 TCP 帧编解码。
//
// 帧格式（小端，与 common/network/message_stream/message_header.h 一致）：
//
//	MessageHeader (24B)
//	  4B  magic         = MESSAGE_HEAD_MAGIC (322122)
//	  4B  meta_size     = 30（gb::Meta 的大小）
//	  8B  data_size     = protobuf body 长度
//	  8B  message_size  = meta_size + data_size
//	Meta (30B，见 protocol.Meta)
//	body（protobuf 序列化字节）
//
// 机器人 ↔ gate、gate ↔ game 的 TCP 专线都用同一套帧；NATS 消息则用
// protocol.Wrap/Unwrap（只拼 30B Meta，没有 24B MessageHeader）。
package tcpframe

import (
	"encoding/binary"
	"errors"
	"fmt"
	"io"

	"gbserver/go_services/internal/common/protocol"
)

const (
	// HeaderSize 是 C++ sizeof(gb::MessageHeader)。
	HeaderSize = 24
	// Magic 对应 C++ MESSAGE_HEAD_MAGIC。
	Magic = 322122
	// MaxMetaSize / MaxMessageSize 与 C++ ValidateMessageHeader 保持一致。
	MaxMetaSize    = 1024
	MaxMessageSize = 16 * 1024 * 1024
)

var (
	ErrBadMagic     = errors.New("tcpframe: magic mismatch")
	ErrBadSize      = errors.New("tcpframe: invalid header size")
	ErrSizeMismatch = errors.New("tcpframe: size mismatch")
	ErrMetaSize     = errors.New("tcpframe: meta_size must be 30 for business frames")
	ErrTooLarge     = errors.New("tcpframe: message exceeds limit")
	ErrShortFrame   = errors.New("tcpframe: short frame")
)

// Header 是 24 字节消息头的结构化视图。
type Header struct {
	Magic       uint32
	MetaSize    int32
	DataSize    int64
	MessageSize int64
}

// Validate 校验魔数、非负、上限与三段一致性（与 C++ 侧同规则）。
func (h Header) Validate() error {
	if h.Magic != Magic {
		return ErrBadMagic
	}
	if h.MetaSize < 0 || h.DataSize < 0 || h.MessageSize <= 0 {
		return ErrBadSize
	}
	if h.MetaSize > MaxMetaSize || h.MessageSize > MaxMessageSize || h.DataSize > MaxMessageSize-int64(h.MetaSize) {
		return ErrTooLarge
	}
	if int64(h.MetaSize)+h.DataSize != h.MessageSize {
		return ErrSizeMismatch
	}
	if h.MetaSize != protocol.MetaSize {
		return ErrMetaSize
	}
	return nil
}

// EncodeHeader 把 Header 写入 buf[0:HeaderSize]。
func (h Header) EncodeHeader(buf []byte) {
	_ = buf[HeaderSize-1]
	binary.LittleEndian.PutUint32(buf[0:4], h.Magic)
	binary.LittleEndian.PutUint32(buf[4:8], uint32(h.MetaSize))
	binary.LittleEndian.PutUint64(buf[8:16], uint64(h.DataSize))
	binary.LittleEndian.PutUint64(buf[16:24], uint64(h.MessageSize))
}

// DecodeHeader 从至少 24 字节的缓冲解析消息头。
func DecodeHeader(buf []byte) (Header, error) {
	if len(buf) < HeaderSize {
		return Header{}, ErrShortFrame
	}
	h := Header{
		Magic:       binary.LittleEndian.Uint32(buf[0:4]),
		MetaSize:    int32(binary.LittleEndian.Uint32(buf[4:8])),
		DataSize:    int64(binary.LittleEndian.Uint64(buf[8:16])),
		MessageSize: int64(binary.LittleEndian.Uint64(buf[16:24])),
	}
	if err := h.Validate(); err != nil {
		return Header{}, err
	}
	return h, nil
}

// Encode 生成完整帧：24B header + 30B Meta + body。
func Encode(meta protocol.Meta, body []byte) ([]byte, error) {
	if len(body) > MaxMessageSize-protocol.MetaSize {
		return nil, ErrTooLarge
	}
	h := Header{
		Magic:       Magic,
		MetaSize:    protocol.MetaSize,
		DataSize:    int64(len(body)),
		MessageSize: int64(protocol.MetaSize) + int64(len(body)),
	}
	frame := make([]byte, HeaderSize+int(h.MessageSize))
	h.EncodeHeader(frame[:HeaderSize])
	meta.Encode(frame[HeaderSize : HeaderSize+protocol.MetaSize])
	copy(frame[HeaderSize+protocol.MetaSize:], body)
	return frame, nil
}

// WriteFrame 把一帧写入 w（适合 net.Conn）。
func WriteFrame(w io.Writer, meta protocol.Meta, body []byte) error {
	frame, err := Encode(meta, body)
	if err != nil {
		return err
	}
	_, err = w.Write(frame)
	return err
}

// ReadFrame 从 r 读取一帧并拆出 Meta 与 body。
func ReadFrame(r io.Reader) (protocol.Meta, []byte, error) {
	head := make([]byte, HeaderSize)
	if _, err := io.ReadFull(r, head); err != nil {
		return protocol.Meta{}, nil, fmt.Errorf("%w: header: %v", ErrShortFrame, err)
	}
	h, err := DecodeHeader(head)
	if err != nil {
		return protocol.Meta{}, nil, err
	}
	rest := make([]byte, h.MessageSize)
	if _, err := io.ReadFull(r, rest); err != nil {
		return protocol.Meta{}, nil, fmt.Errorf("%w: body: %v", ErrShortFrame, err)
	}
	meta, err := protocol.UnmarshalMeta(rest[:h.MetaSize])
	if err != nil {
		return protocol.Meta{}, nil, err
	}
	return meta, rest[h.MetaSize:], nil
}
