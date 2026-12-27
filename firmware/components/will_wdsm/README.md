# will_wdsm

## 分布式共享内存

新应用使用 [memory.h](include/willos/wdsm/memory.h) 的 will_mem 接口。[ownership.c](src/ownership.c) 负责预留、冻结、授权后点对点推送、决议恢复和独占读写。使用和释放都由当前持有者负责。迁移按页占用事务槽位，最多三页同时推进。当前领导者的任期通过视图版本对迁移消息进行隔离。

## 远端访问

只读快照使用 `will_mem_fetch`，最多三项远端读取可通过独立队列同时推进。传输完成和应用锁页请求通知服务任务继续执行。释放后的映射页在维护时段分片清零，清零完成后才能重新分配。修改数据前使用 `will_mem_acquire` 取得所有权，也可以通过 `will_runtime_apply` 在持有者执行已注册的短函数。旧的权证、租约和写回接口已移除。

参见[内存模型和升级说明](../../../docs/memory-model.md)与[通信协议](../../../docs/wcp/protocol_spec.md)。
