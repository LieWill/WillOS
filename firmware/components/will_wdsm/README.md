# will_wdsm

## 分布式共享内存

新应用使用 [memory.h](include/willos/wdsm/memory.h) 的 will_mem 接口。[ownership.c](src/ownership.c) 负责预留、冻结、授权后点对点推送、决议恢复和独占读写。使用和释放都由当前持有者负责。

## 旧页面兼容

为已分配的非托管逻辑页提供远程读取、有限缓存、写权限租约和脏范围写回。物理所有者绑定实际缓冲区，签发并检查字节范围权证。非重叠范围可分别写入，重叠写请求会受到权限检查。旧视图、旧权证和重复提交由所有者校验。

旧页面数据请求也由通信双方直接交换。写回超时会保留未确认的脏数据，可用原请求 ID 重试。公共入口为 [memory.h](include/willos/wdsm/memory.h) 和 [certificate.h](include/willos/wdsm/certificate.h)。[内存模型](../../../docs/memory-model.md)

V2 的只读快照、业务任务固定访问、离线只读与迁移恢复语义见 [内存模型](../../../docs/memory-model.md)。升级时全组使用相同版本的 [WCP 协议](../../../docs/wcp/protocol_spec.md)。
