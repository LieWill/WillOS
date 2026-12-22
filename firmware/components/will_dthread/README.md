# will_dthread

## 分布式线程管理

按稳定函数 ID 和版本在目标节点创建预注册任务。目标检查成员会话和本地资源后，通过 [will_sched](../will_sched/README.md) 执行入口。请求携带序列化参数，并使用创建请求 ID 防止重放时重复启动任务。

支持资源查询、完成通知、状态查询、协作取消和结果回收。公共入口为 [service.h](include/willos/dthread/service.h)。当前执行路径使用固件预注册入口。
