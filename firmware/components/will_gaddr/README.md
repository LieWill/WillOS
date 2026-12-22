# will_gaddr

## 全局逻辑地址管理

以统一的基址和页大小把逻辑地址拆分为页号与页内偏移，提供页面状态、归属、代次查询和可用页位图。当前地址空间包含 16 个逻辑页。

节点基于当前目录记录异步申请、迁移或释放指定页。分配代次与所有权版本分开校验。主节点通过 [will_txn](../will_txn/README.md) 协调提交，阻止同一页被重复分配。接口只操作页的逻辑标识和归属。实际数据访问由 [will_wdsm](../will_wdsm/README.md) 提供。公共入口为 [gaddr.h](include/willos/gaddr/gaddr.h)。
