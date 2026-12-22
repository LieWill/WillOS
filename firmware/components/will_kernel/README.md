# will_kernel

## 本地内核预留组件

此目录预留给本地线程上下文、等待队列、事件、同步原语、定时器和异常分发等内核能力。

当前只有构建骨架。本地任务和同步原语由 ESP-IDF 的 FreeRTOS 提供。应用通过 [will_sched](../will_sched/README.md) 使用已实现的任务管理接口。
