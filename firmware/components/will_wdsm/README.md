# will_wdsm

## 分布式共享内存

新应用使用 [memory.h](include/willos/wdsm/memory.h) 的 will_mem 接口。[ownership.c](src/ownership.c) 负责预留、冻结、授权后点对点推送、决议恢复和独占读写。使用和释放都由当前持有者负责。

## 远端访问

只读快照使用 `will_mem_fetch`。修改数据前使用 `will_mem_acquire` 取得所有权，也可以通过 `will_runtime_apply` 在持有者执行已注册的短函数。旧的权证、租约和写回接口已移除。

参见[内存模型和升级说明](../../../docs/memory-model.md)与[通信协议](../../../docs/wcp/protocol_spec.md)。
