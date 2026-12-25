package protocol

// 本服务对外暴露的 NATS subject。命名约定：
//
//	<domain>.cmd.<action>   同步命令（Request/Reply），对应 C++ NatsManager::Request
//	<domain>.evt.<event>    异步事件（Publish/Subscribe），对应 C++
//	                        NatsManager::Publish / Subscribe
//
// 新增接口时先把 subject 常量集中在这里，并在 proto/契约文档中登记，
// 避免 C++ 与 Go 两侧硬编码字符串不一致。
const (
	// SubjectCmdEcho 演示用的同步命令：原样返回请求 body。
	// C++ 侧：NatsManager::Instance()->Request<Resp>("template.cmd.echo", meta, req)
	SubjectCmdEcho = "template.cmd.echo"

	// SubjectEvtDemo 演示用的异步事件：Go 处理完业务后通知 C++。
	// C++ 侧订阅该 subject；若当前无订阅者，Publish 会被 NATS 丢弃。
	SubjectEvtDemo = "template.evt.demo"
)
