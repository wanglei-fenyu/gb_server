// Command scene_switch 向指定 scene 实例定向发一条跨实例切图消息，并打印 SceneReply。
//
// subject 由 msgids.InstanceSubject("scene", "switch", instance) 生成逻辑名
// scene.switch.<id>，natsclient 发送时前置集群名（<cluster>.scene.switch.<id>）。
// 各 scene 实例只订阅自己那一条且不带队列组，
// 因此发布方点名哪台实例就只有哪台处理（不会负载均衡、不会重复消费）。
//
// 一次跨实例切图 = 给旧实例发 leave + 给新实例发 enter 两条定向消息：
//
//	go run ./cmd/scene_switch -instance 1 -player 1001 -slice 9001 -op leave
//	go run ./cmd/scene_switch -instance 2 -player 1001 -slice 9002 -op enter
//
// 帧格式复用客户端直连的 Meta + SceneClientMessage，回包复用 SceneReply。
package main

import (
	"bufio"
	"context"
	"flag"
	"fmt"
	"io"
	"log/slog"
	"os"
	"strings"
	"time"

	"google.golang.org/protobuf/proto"

	"gbserver/go_services/internal/common/msgids"
	"gbserver/go_services/internal/common/natsclient"
	pb "gbserver/go_services/protobuf"
)

const (
	opEnter uint32 = 0 // 进入/切换场景（与 scene_shard.h 的 kSceneOpEnter 一致）
	opLeave uint32 = 1 // 离开当前场景（kSceneOpLeave）
)

// buildRequest 生成定向 subject 与消息体，纯逻辑便于单测。
func buildRequest(instance int, player, slice uint64, op string, sequence uint64) (string, []byte, error) {
	subject := msgids.InstanceSubject("scene", "switch", instance)
	if subject == "" {
		return "", nil, fmt.Errorf("实例号 %d 非法（应为 1..100）", instance)
	}
	if player == 0 {
		return "", nil, fmt.Errorf("player 不能为 0")
	}
	var code uint32
	switch op {
	case "enter":
		code = opEnter
		if slice == 0 {
			return "", nil, fmt.Errorf("enter 必须指定 slice")
		}
	case "leave":
		code = opLeave
	default:
		return "", nil, fmt.Errorf("op 只支持 enter / leave，收到 %q", op)
	}
	body, err := proto.Marshal(&pb.SceneClientMessage{
		PlayerId: player,
		SceneId:  slice,
		Op:       code,
		Sequence: sequence,
	})
	if err != nil {
		return "", nil, fmt.Errorf("编码 SceneClientMessage 失败: %w", err)
	}
	return subject, body, nil
}

// dotEnvValue 从环境变量或项目 resource/config/.env 中取键值（场景：NATS URL / 集群名）。
func dotEnvValue(envKey, fallback string) string {
	if v := os.Getenv(envKey); v != "" {
		return v
	}
	for _, p := range []string{"../resource/config/.env", "../../resource/config/.env", "resource/config/.env"} {
		f, err := os.Open(p)
		if err != nil {
			continue
		}
		s := bufio.NewScanner(f)
		for s.Scan() {
			line := strings.TrimSpace(s.Text())
			if v, ok := strings.CutPrefix(line, envKey+"="); ok {
				f.Close()
				return strings.Trim(strings.TrimSpace(v), `"`)
			}
		}
		f.Close()
	}
	return fallback
}

// natsURL 依次取 -nats、GB_NATS_URL 环境变量、项目 resource/config/.env、默认值。
func natsURL(flagValue string) string {
	if flagValue != "" {
		return flagValue
	}
	return dotEnvValue("GB_NATS_URL", "nats://127.0.0.1:4222")
}

func main() {
	var (
		instance = flag.Int("instance", 1, "目标 scene 实例号 1..100")
		player   = flag.Uint64("player", 0, "玩家 ID（必填）")
		slice    = flag.Uint64("slice", 0, "目标/当前片 ID（enter 必填）")
		op       = flag.String("op", "enter", "enter | leave")
		url      = flag.String("nats", "", "NATS 地址，默认读 GB_NATS_URL 或 resource/config/.env")
		cluster  = flag.String("cluster", "", "集群名，默认读 GB_CLUSTER 或 resource/config/.env")
		timeout  = flag.Duration("timeout", 2*time.Second, "请求超时")
	)
	flag.Parse()

	seq := uint64(time.Now().UnixNano())
	subject, body, err := buildRequest(*instance, *player, *slice, *op, seq)
	if err != nil {
		fmt.Println("参数错误:", err)
		os.Exit(2)
	}

	addr := natsURL(*url)
	clusterName := *cluster
	if clusterName == "" {
		clusterName = dotEnvValue("GB_CLUSTER", "")
	}
	log := slog.New(slog.NewTextHandler(io.Discard, nil))
	c, err := natsclient.Connect(addr, "scene-switch", log,
		natsclient.Options{RequestTimeout: *timeout, Cluster: clusterName})
	if err != nil {
		fmt.Println("连接 NATS 失败:", err)
		os.Exit(1)
	}
	defer c.Close()

	ctx, cancel := context.WithTimeout(context.Background(), *timeout+time.Second)
	defer cancel()
	_, resp, err := c.Call(ctx, subject, msgids.TypeSceneSwitch, body)
	if err != nil {
		fmt.Printf("subject=%s err=%v\n", subject, err)
		os.Exit(1)
	}
	var reply pb.SceneReply
	if err := proto.Unmarshal(resp, &reply); err != nil {
		fmt.Printf("subject=%s 解码 SceneReply 失败: %v (%d bytes)\n", subject, err, len(resp))
		os.Exit(1)
	}
	fmt.Printf("subject=%s code=%d message=%s player_id=%d scene_id=%d op=%d sequence=%d\n",
		subject, reply.GetCode(), reply.GetMessage(), reply.GetPlayerId(),
		reply.GetSceneId(), reply.GetOp(), reply.GetSequence())
	if reply.GetCode() != 0 {
		os.Exit(1)
	}
}
