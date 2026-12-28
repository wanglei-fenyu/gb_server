package robot

import (
	"errors"
	"net"
	"time"

	kcp "github.com/xtaci/kcp-go/v5"
)

// DialKCP 建立到 scene 的 KCP 连接。
//
// C++ 侧 KcpListener / KcpTransport 用的是裸 ikcp：UDP 包前 4 字节就是 conv，
// 不加加密、不加 FEC，MTU 1400、nodelay(1,10,2,1)、窗口 128/128。
// 因此这里必须用 kcp.DialWithOptions(addr, nil, 0, 0) 的裸模式，
// 并把 KCP 参数调到与服务端一致，否则双方虽然都能收发 UDP 却解不出对方的段。
//
// UDP 没有握手，DialWithOptions 返回只代表本地通路就绪；真正的可达性由
// scene_enter 用例的首包（SceneClientMessage → SceneReply）验证。
// 上层帧格式与 TCP 完全相同（24B MessageHeader + 30B Meta + protobuf），
// 所以连接建立后直接复用 tcpframe.ReadFrame / WriteFrame。
func DialKCP(addr string, timeout time.Duration) (net.Conn, error) {
	if addr == "" {
		return nil, errors.New("robot: scene KCP 地址为空")
	}
	sess, err := kcp.DialWithOptions(addr, nil, 0, 0)
	if err != nil {
		return nil, err
	}
	sess.SetNoDelay(1, 10, 2, 1)
	sess.SetWindowSize(128, 128)
	sess.SetMtu(1400)
	if timeout > 0 {
		_ = sess.SetDeadline(time.Now().Add(timeout))
	}
	return sess, nil
}
