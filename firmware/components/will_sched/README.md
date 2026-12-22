# will_sched

## 本地调度与任务放置

封装 FreeRTOS 任务的创建、状态查询、暂停、恢复、取消和回收。暂停与取消在任务主动调用检查点时生效。资源快照记录采样时间、可用片内堆、可用栈空间、任务数量和空闲槽位。启用相应的 ESP Timer 运行统计时，快照也提供 CPU 负载。

放置策略依据节点可达性、快照时效和资源要求筛选节点。目标节点在创建任务前重新检查本地资源。公共接口为 [scheduler.h](include/willos/sched/scheduler.h)。跨节点任务生命周期由 [will_dthread](../will_dthread/README.md) 管理。
