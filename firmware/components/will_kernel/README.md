# will_kernel

提供与硬件无关的内核时序原语。当前接口 `will_kernel_wait_ticks` 把单调时钟的绝对截止时间转换为向上取整的等待 tick。无线服务使用它统一计算网络、业务和 MAC 回调看门狗的唤醒时间。

[will_sched](../will_sched/README.md) 负责本地任务生命周期、资源声明及任务放置。[will_mm](../will_mm/README.md) 负责内存页和映射生命周期。任务切换、信号量和队列由 FreeRTOS 提供，平台适配层负责把抽象时序和硬件事件接入对应的平台 API。
