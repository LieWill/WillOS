# will_protocol

## WCP 线协议定义

定义 WCP 的协议版本、消息类型和固定 40 字节的小端序帧头。帧头记录源及目标节点、序列号、事务或请求标识、双方启动代次和分片信息。编解码器检查版本、标志、长度和分片字段，按字节序列化。

公共入口为 [wcp_wire.h](include/willos/protocol/wcp_wire.h)。发送调度和认证由 [will_net](../will_net/README.md) 实现。[协议规格](../../../docs/wcp/protocol_spec.md)
