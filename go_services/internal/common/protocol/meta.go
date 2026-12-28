// Package protocol 定义与 C++ 服务互通的最小线协议。
//
// 关键约束：gb_server 的 NatsManager 在每条 NATS 消息的 body 前都会拼接
// 一个 30 字节的 C++ `Meta`（#pragma pack(1)，小端机器上的内存布局）：
//
//	偏移  长度  字段
//	0     1     mode         uint8   (0=Msg 1=Request 2=Response)
//	1     8     user_unique_id uint64
//	9     4     type         uint32
//	13    1     compress_type int8
//	14    8     method       uint64
//	22    8     sequence     uint64
//	合计 30 字节
//
// Go 侧发送/接收消息都必须经过 Wrap / Unwrap，否则 C++ 侧解析出的 body
// 会错位，或者收到 Go 的消息时前 30 字节被当成 Meta 吃掉。
//
// 业务 body 的编码由具体契约决定：
//   - 与 C++ 的 protobuf 接口：body 为序列化后的 proto 字节（见 resource/proto/）
//   - 纯 Go 内部/HTTP 透传：建议 UTF-8 JSON，便于调试
package protocol

import (
	"encoding/binary"
	"errors"
	"fmt"
)

// MetaSize 是 C++ `sizeof(gb::Meta)`，两端必须严格一致。
const MetaSize = 30

// 消息模式，对应 C++ `gb::MsgMode`。
const (
	ModeMsg      uint8 = 0 // 普通消息（发布/订阅）
	ModeRequest  uint8 = 1 // 请求
	ModeResponse uint8 = 2 // 响应
)

// ErrShortPayload 表示 payload 长度不足一个 Meta 头。
var ErrShortPayload = errors.New("protocol: payload shorter than Meta header")

// Meta 与 C++ `gb::Meta` 的 30 字节打包布局逐字段对应。
type Meta struct {
	Mode         uint8
	UserUniqueID uint64
	Type         uint32
	CompressType int8
	Method       uint64
	Sequence     uint64
}

// MarshalBinary 按 C++ pack(1) 布局编码为小端 30 字节。
func (m Meta) MarshalBinary() []byte {
	buf := make([]byte, MetaSize)
	m.Encode(buf)
	return buf
}

// Encode 把 Meta 写入 buf[0:MetaSize]。
func (m Meta) Encode(buf []byte) {
	_ = buf[MetaSize-1]
	buf[0] = m.Mode
	binary.LittleEndian.PutUint64(buf[1:9], m.UserUniqueID)
	binary.LittleEndian.PutUint32(buf[9:13], m.Type)
	buf[13] = byte(m.CompressType)
	binary.LittleEndian.PutUint64(buf[14:22], m.Method)
	binary.LittleEndian.PutUint64(buf[22:30], m.Sequence)
}

// UnmarshalMeta 从 payload 前 30 字节解析 Meta，不处理 body。
func UnmarshalMeta(payload []byte) (Meta, error) {
	if len(payload) < MetaSize {
		return Meta{}, fmt.Errorf("%w: got %d, need %d", ErrShortPayload, len(payload), MetaSize)
	}
	return Meta{
		Mode:         payload[0],
		UserUniqueID: binary.LittleEndian.Uint64(payload[1:9]),
		Type:         binary.LittleEndian.Uint32(payload[9:13]),
		CompressType: int8(payload[13]),
		Method:       binary.LittleEndian.Uint64(payload[14:22]),
		Sequence:     binary.LittleEndian.Uint64(payload[22:30]),
	}, nil
}

// Wrap 生成「Meta 头 + body」的完整 NATS payload。
func Wrap(meta Meta, body []byte) []byte {
	payload := make([]byte, MetaSize+len(body))
	meta.Encode(payload)
	copy(payload[MetaSize:], body)
	return payload
}

// Unwrap 拆出 Meta 与 body；body 是 payload 的切片，调用方不要长期持有。
func Unwrap(payload []byte) (Meta, []byte, error) {
	meta, err := UnmarshalMeta(payload)
	if err != nil {
		return Meta{}, nil, err
	}
	return meta, payload[MetaSize:], nil
}

// ReplyMeta 基于请求 Meta 构造响应 Meta：沿用上下文（用户/方法/序列号），
// 将 mode 置为 Response。C++ 的 Request 只按 sequence 关联，但保留上下文
// 便于全链路日志与追踪。
func ReplyMeta(req Meta) Meta {
	return Meta{
		Mode:         ModeResponse,
		UserUniqueID: req.UserUniqueID,
		Type:         req.Type,
		CompressType: 0,
		Method:       req.Method,
		Sequence:     req.Sequence,
	}
}
