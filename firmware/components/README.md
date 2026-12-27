# WillOS 固件组件

以下是固件中各组件的职责和接口入口。任务验收进度见 [实施状态](../../docs/implementation-status.md)。

## 公共基础与本地资源

| 模块 | 功能 |
| --- | --- |
| [will_common](will_common/README.md) | 公共类型与工具 |
| [will_port](will_port/README.md) | 硬件与底层适配 |
| [will_kernel](will_kernel/README.md) | 平台无关时序原语与截止时间换算 |
| [will_mm](will_mm/README.md) | 私有堆与托管对象的内存预留与释放 |
| [will_mmu](../../docs/vmem.md) | 固定窗口验证、缓存同步和 Linux 映射权限 |
| [will_sched](will_sched/README.md) | 本地调度与任务放置 |

## 通信、成员与事务

| 模块 | 功能 |
| --- | --- |
| [will_protocol](will_protocol/README.md) | WCP 线协议定义 |
| [will_net](will_net/README.md) | WCP 网络通信 |
| [will_rpc](will_rpc/README.md) | 远程请求与响应 |
| [will_member](will_member/README.md) | 成员会话、任期与视图管理 |
| [will_txn](will_txn/README.md) | 资源归属事务、WAL 与快照 |

## 分布式服务与运行时

| 模块 | 功能 |
| --- | --- |
| [will_gaddr](will_gaddr/README.md) | 全局逻辑地址管理 |
| [will_wdsm](will_wdsm/README.md) | 分布式共享内存 |
| [will_wcode](will_wcode/README.md) | 分布式代码目录与加载准备 |
| [will_dthread](will_dthread/README.md) | 分布式线程管理 |
| [will_runtime](will_runtime/README.md) | 生命周期、事件驱动服务装配与应用入口 |
| [will_telemetry](will_telemetry/README.md) | 轻量遥测汇总与串口输出 |
