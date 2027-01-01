# WillOS 256页透明内存与 Footer v3 更新

基线 `74f1919`。此次实现 C61 真实1 MiB透明页池、4 KiB数据页动态PMA工作集、
16 KiB WCODE Footer v3 专用缓存和 metadata-first 启动扫描。

## 默认与升级

- **P0**：仅在支持C61、PSRAM、真实16 KiB shared-trap 和 P2P集群时默认透明。
  普通非P2P或本地运行时不变。`CONFIG_WILL_WDSM_TRANSPARENT_PAGES=n`
  整体回退旧 ordinary P2P。所有成员须一致启用及使用同数值VA（默认
  `0x42100000`）。新layout7与原layout6即使同VA也不混用；旧NVS不自动
  擦除/迁移。地址或持久目录不兼容停机并提示回退，不隐性混用。
- **P2**：支持的C61 16 KiB trap 默认Footer/lazy。仅当
  `--footer-production` 可信Manifest wrapper和实际独立
  `will_code_footer` 分区均具备时启用；旧包（包括16,380B旧页）或缺区
  回退集中索引；64KiB/其他不支持配置不选Footer。`CONFIG_WILL_WCODE_FOOTER_CACHE=n`
  回退旧索引，`CONFIG_WILL_WCODE_FOOTER_LAZY_SCAN=n`回退完整eager扫描。
- 新装默认表在原有分区之后增设`0x700000–0x800000`专有Footer区。
  **不自动替换在用设备分区表**。历史部分设备曾在该地址使用旧will_code或
  未分区实验区，应检查实际分区与备份；App-only升级保留实际表。旧索引、
  旧实验Footer、未知半写内容不混用。详见[Footer 部署](footer-production.md)。

## 双 C61 真实 P0

两端同CPU VA`0x42100000–0x421fffff`、真实PSRAM PA起点`0x24000`，
64个16KiB硬件映射连续。唯一1MiB backing后两端各余1,046,384B PSRAM。
原1MiB高对齐请求因TLSF保守空间查找失败；新分配公开API小对齐probe、
临时prefix、独立自然对齐申请后释放prefix，不改heap内部元数据。

- 256个逻辑页真实分配（5.864s）。0–3页实际16KiB合并grant，首次4次
  硬件故障/恢复，第二遍0次，4096词遍历6.442→2.541ms；5/6保守分离。
- 4个离散热页3 grant轮换，两遍各4次本地L2故障恢复、无数据迁移，
  4096词遍历6.344/6.077ms。受控复制read/write及真实远端4B Fetch通过。
- 页1、最高255跨板往返，另8/16/24/127四页双向迁移逐项正确，共12次
  正常L3。单页4次完整应用scope均27.726ms（含缺页和两遍校验，不是
  旧显式acquire纯迁移计时）；四页首遍102.583/99.741ms。
- stale generation拒绝；锁持有期间远端缺页10s超时且无恢复/数据迁移。
  解锁后可能接受迟到请求导致迁出再回迁、源数据逐项正确；超时未知不代表
  远端永久无后续流量。下一步可优化取消/锁BUSY回执。
- 正常scope末3 grant全撤销，宽deny保持，局部复制观测IRQ-off约46µs，
  不是全系统实时性上界。未证明多worker/DMA任意隔离；无回收锁定PMA、
  无后备裸指针。九节点模型不是九板RF。

## 双 C61 真实 P2

同两页共32,504B有效代码、同角色/HT20 72.2Mbps实际RF，每种8RPC，
各一次独立冷装：

| 项目 | 旧集中索引 | Footer |
|---|---:|---:|
| 已open后双页冷调用 |373.288 ms|263.874 ms|
| NOR Program |42,872 B|32,768 B|
| 新空区擦除 |12×4KiB|0|
| 热1000次 |19.048 ms|19.416 ms|
| 完整重开（原eager对比）|46.171 ms|255.558 ms|

真实退休1页55.607ms（marker4B+擦4扇区），再拉取16252B重装126.756ms，
64槽重扫恢复两页。64物理槽不等于64同时可执行VP；可信Manifest目前32VP，
主机验证满槽/LRU、pin/BUSY、旧代与模拟断电。

**Metadata-first再优化**：同已提交两页真实只读A/B（硬拒绝program/erase，
禁新pull）：

| 项目 | Eager | 默认Lazy |
|---|---:|---:|
| 启动扫描及映射准备 |250.637 ms|31.728 ms|
| 内部扫描 |229.556 ms|12.984 ms|
| 原取指恢复/执行 |1.905 ms|1.919 ms|
| 完整重开 |252.542 ms|33.647 ms|

完整重开少86.7%；两真实取指异常、hits2、结果43，0下载/0 program/0 erase。
Lazy扫全64尾部；非FF尾整页校验，62个FF尾仅未确认候选，写前完整核验
16KiB并维护真实shadow spare。FF尾残片/读失败、未知与旧数据不自动复用。
真实掉电未测（host模型不等于物理断电）。实机仅App-only与独立授权缓存，
既有boot/partition/NVS/旧cache保持，测试均手工启用。原始日志和备份不入库。

## 最终验收

- 组合源码 CTest 223/223（ASan/UBSan，九节点八种seed，实际RV32 15.2工具链），
  独立PMA范围模型覆盖256页/100,000次随机状态转换；配置审计通过。
- 双板P0最终13个正常scope、2个拒绝用例，累计63,488个32-bit词逐项验证；
  43次成功硬件故障恢复，均未出现数据校验错误。P2只读最终重开两模式均通过。
- 支持的fresh peer生产配置只需启用P2P，即自动选透明页池、Footer和lazy；
  C61正式镜像949,744B，16KiB MMU，二进制新分区表仅追加Footer专有区；
  显式legacy透明n/Footer n、原MMU16trap分区的932,400B镜像亦独立编译验证。
  现役板仅保留手动测试镜像和原分区表，无新数据区写入；最后全片审计
  两板的已用旧缓存和受保护区域逐字节不变。
