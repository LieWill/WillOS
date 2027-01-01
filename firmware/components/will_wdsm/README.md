# will_wdsm

## 分布式共享内存

新应用使用 [memory.h](include/willos/wdsm/memory.h) 的 will_mem 接口。[ownership.c](src/ownership.c) 负责预留、冻结、授权后点对点推送、决议恢复和独占读写。使用和释放都由当前持有者负责。迁移按页占用事务槽位，最多三页同时推进。当前领导者的任期通过视图版本对迁移消息进行隔离。

## 普通 256 页后备池

每节点从 PSRAM 预留 16×64 KiB = 1 MiB，256×4 KiB 固定逻辑号后备槽。四个软件驻留段按访问选择本机组；只更新索引和位图，不进行物理数据整理或硬件 PMA 授权，也不增加无线事务。页级所有权、代次和冻结状态仍由 WDSM 验证。详见[内存池](../../../docs/memory-pool.md)。

## C61 全范围透明页池（P0、显式实验）

启用 mode6 时，在 runtime 建立之前必须成功预留单个自然对齐、连续映射且各节点数值 VA 一致的 1 MiB PSRAM 区；这一区域就是 256 个 4 KiB 页的实际后备，不再分配重复传统池。目录地址不一致、无法保留完整区域或不是认证 P2P 成员组时禁止启用；旧固件持久目录不能无条件迁移。

- 仍只有一个受控应用 worker；调用 will_vmem_run_refs 提交当前分配代次的页基址引用列表，列表内必须互不重复，开始先经 owner 检查目录与本地活跃页。仅此 scope 中已明确登记的页允许处理真实读/写缺页；未登记的异常仍交给芯片异常处理器，未提供一般任意任务内存隔离。
- L1 为已有硬件许可的直接访问；L2 为无本地许可但本地拥有有效未锁页，由 owner 重新授权，无无线请求；L3 为真正的 P2P 所有权迁移。PMA 的有限授权槽可造成重复 L2，不应用缺页次数直接推导网络迁移次数。 受控 scope 在全部引用通过验证且 worker 尚未执行时，最多提前授予三个有效、未锁本地页，保持远端页拒绝并在 scope 结束撤权。完整页迁移可使用先拒绝访问且未发布的目标槽，只有整页校验/覆盖后才允许发布，普通新页仍清零，失败/取消仍清理。
- scope 内的全部已登记页保持逻辑 pin；其他节点不能迁移其本地活跃数据，释放、锁变更和 service-copy 不与该 scope 竞争。两个各自 scope 互等对方已 pin 页时可能超时；此时不得抢占或恢复被冻结的旧副本。成功、失败和异常恢复后的 scope 退出均经 owner 清除全部应用授权。
- will_mem_read / will_mem_write、will_mem_fetch / will_mem_fetchv 与既有 owner Apply 使用独立私有缓冲和短权限窗口复制，不返回物理后备指针。旧 will_vmem_access 等借出服务裸指针的接口保持受保护模式拒绝。引用之外不得保留/传递裸 VA；网络任务和中断不得在授权窗口内执行。
- 这是同一地址、同一后备的受控实验，不等于无线零拷贝、多 worker 支持或所有应用普遍兼容。未完成实际两板地址、页状态以及异常门槛前，生产传统配置保持原有行为。

## 远端访问

只读快照使用 `will_mem_fetch`，本机最多三项远端读取可通过独立队列同时推进。同一服务轮已就绪、目标及目标启动代次相同的 2–3 笔读取可合并为一个 P0 请求（批头为数量字节，每项含独立 32 位请求 ID 和原 35 字节头，最多 118 字节）；无额外等待凑批，单笔仍使用原请求和即时小回复。批请求整体接纳或拒绝，回复、截止时间及输出缓冲仍逐项独立；单项超时不会取消其余项。发送方遇 P0 暂满时保留本地请求槽至原截止时间；持有者按来源保留每个 peer 最多三个延期回复描述符（八节点共 24 个固定槽，最多 21 个远端在用），最长 2 秒，轮转申请原有 WCP 载荷池，不增加大载荷缓存。延迟读取在实际复制时复核视图、代次、所有权和冻结状态，快照不是请求到达时的永久副本。传输完成和应用锁页请求通知服务任务继续执行。释放后的映射页在维护时段分片清零，清零完成后才能重新分配。修改数据前使用 `will_mem_acquire` 取得所有权，也可以通过 `will_runtime_apply` 在持有者执行已注册的短函数。旧的权证、租约和写回接口已移除。

参见[内存模型和升级说明](../../../docs/memory-model.md)与[通信协议](../../../docs/wcp/protocol_spec.md)。

### Supported C61 default transparent peer profile

The 256-page guarded backing is now selected by default within the supported
C61 / PSRAM / hardware 16 KiB shared-trap / P2P cluster profile. Non-peer and
local profiles retain the existing backend. Set CONFIG_WILL_WDSM_TRANSPARENT_PAGES=n
on every member to return to ordinary peer-page custody. Transparent startup
validates the configured common VA (default 0x42100000) and layout marker 7.
Old marker 6 and persisted directories are not automatically converted or
erased; do not mix the two deployments, even if their numerical base
addresses coincide. Reservation or layout mismatch fails closed. The
controlled worker must declare current page refs; this is not unrestricted
pointer execution or arbitrary task isolation.
