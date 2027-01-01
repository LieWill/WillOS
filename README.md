# WillOS

**面向资源受限嵌入式设备的轻量级分布式计算与控制系统**

WillOS 基于 ESP-IDF / FreeRTOS，为 ESP32-C61（目标模组 N8R2）提供统一的全局逻辑地址、可迁移所有权的分布式共享内存（WDSM）、代码目录和远程线程服务。节点通过自定义的 **WillOS Communication Protocol (WCP v8)** 在 ESP-NOW 上直接通信，不依赖 IP 路由器。

当前集群采用配置指定的单领导者协调、节点间直连的数据面。默认支持 1 个本地节点或最多 8 个集群节点（含领导者），另有九节点协调模拟配置，所有节点使用同一套源代码，分别配置角色、节点 ID、MAC 地址和密钥。

[双 C61 标准基准套件 v2](benchmarks/README.md) 提供手动武装、严格双端配置/速率/协商验证、双串口采集与同口径 AB/BA 性能对照。默认不执行代码 Flash 写入。

## 2027-01-01 更新：16 KiB 硬件透明代码执行 scope

在原 WCODE 受控硬件异常路径上增量实现，无需新增软件分页循环。生产原有 `will_wcode_run` / `will_wcode_controlled_call` 已采用硬件 guard→worker 恢复指令；较老显式 benchmark 却在每一笔热函数调用反复调用 acquire/release，不代表透明路径固有开销。

### 实现与约束

- 新 `will_wcode_execute_scope(manifest, id, version, abi, body, ctx)`：实际 MMU 须为16 KiB；校验 immutable active manifest、准确入口与ABI/版本，错配不执行回调。合法的内部栈应用 worker 在独占受控 scope 内按已声明 ABI 直接调用借用入口地址，可连续多次或条件跨页，无需每次调用进行任何分页 API、pin、映射查找或 touch。禁止入口指针/执行栈地址逃逸到其他 task、ISR 或 scope 外。C61 的映射窗口由全局单 worker 串行保护，并非安全隔离任意不可信代码的通用MMU。
- 入口批量 pin 已映射执行页；取指落在硬件全零 guard 才触发真实非法指令异常（mcause=2），ISR仅保存现场转本地 trampoline，独立 worker 交由网络 owner 拉取、验证、映射，检查恢复点并继续原 PC；新页保持 pin 至 scope 结束，保护跨页返回。执行页/可能返回页不能在 scope 中淘汰或重新映射。其他 task 请求执行、stop、evict 返回 BUSY。错误中止不自动回放用户函数。
- 共用代码、透明数据 scope 双向互锁：数据外层/代码内层（同一 worker）为唯一允许顺序，反向、跨 task 拒绝；loader fault 不误当数据 fault 重放，退出核对全部 pin。生产 loader 用 runtime application_task 前置 gate 拒绝网络 owner 执行用户代码。16KiB DTHREAD 受控入口复用新 scope；旧显式调用保持兼容。Packer 仍限制跨页引用为控制转移，不能依赖全零 guard 捕获普通数据读取；不扩展任意动态 manifest、并行多个共享MMU worker。
- 显式路径单独优化：移除每热命中 touch() 全槽重复扫描。热状态不新增时只更新参考位/年龄，只有 cold→hot 一次晋升才扫描原10槽热集合上限并按原规则降级。lookup/release 预取实际槽数。先前优化加入的每60槽循环条件调用 `slot_count` 在 -Og 生成汇编为每次 61 个额外函数调用，是真实回退原因之一；新修复未放宽页身份或保护规则。

### 同一 C61、同一镜像的只读热对照

固定 160 MHz、真实16 KiB MMU/512表项、使用 实验板 A 已经校验的两页 Footer 缓存，同一跨页函数（每笔返回43）。三种模式各30组×1,000次，共90,000次通过。旧/新显式模式每次获取两页→函数→各释放，旧模式为编译专用的真实原实现、没有人工加延迟。非原历史单页负载，不能把两页基准与其数值当同环境直接回退率。

| 模式（每次） | 均值 µs | P50 µs | P95 µs | 均值周期 |
| --- | ---: | ---: | ---: | ---: |
| 旧显式双页 | 36.094 | 36.110 | 36.186 | 5775.0 |
| 优化后显式双页 | 11.415 | 11.425 | 11.479 | 1826.5 |
| 透明直接函数循环本体 | 0.1954 | 0.195 | 0.196 | 31.26 |
| 透明含scope和诊断快照摊销（1,000次/批） | 0.2692 | 0.269 | 0.293 | 43.15 |

显式优化同口径均值−68.4%；直调含诊断摊销较旧−99.25%，**不是零CPU成本**（实际循环本体约31.26周期）。诊断快照独立计时 P50 42µs/批；scope进出及残余检查 P50 30µs、P95 41µs/批。快照仅在测量前后读，同一 ACTIVE scope 热循环中 hardware guard faults、mapping hits、downloads、program、erase 均零增量；离线禁用RF。条件不走分支只产生第1页一次真实硬件fault，后续实际跨页产生第2页一次fault并恢复返回，1024个数据逐字检查、和值1,047,552。错误身份/版本/ABI不执行body；第二个worker的scope/stop/evict BUSY，现有跨页调用返回正确。两页均原有只读缓存（不是无线冷装）。完整ASan/UBSan与九节点等主机回归242/242；另组15个相关主机模型通过，非实机重复计数。

### 双 C61：真实无线首次取指缺页

沿用同一两页函数和固定 HT20 72.2 Mbps、加密WCP、双板真实16 KiB硬件。采用隔离获授权的空白缓存，仅请求端可编程前两页、硬限32,768 B且禁止擦除；提供端零缓存写入。

| 操作 | 耗时 | 真实guard fault | 下载字节 |
| --- | ---: | ---: | ---: |
| 条件不跳转，只需页1 | 113.319 ms | 1 | 16,252 |
| 条件跳转，首次需页2 | 114.394 ms | 1 | 16,252 |
| 已映射同scope连续直接调用30,000次 | 7.184 ms（约0.2395 µs/次） | 0 | 0 |

提供端实际分片业务请求4/0→4/4→4/4，未执行分支不拉页2。后续30,000次循环逐调用校验正确，校验和900,000,000；测量窗口内实际软件分页fault、硬件fault、下载字节、TX/RX/重试、Flash写/擦增量均0。全流程还验证网络owner进入scope拒绝、错误版本/ABI不执行body、并发请求/stop/evict BUSY、取消仅一次不重放、卸载后OFFLINE。启动双方PHY均确认；整轮提供端有1次MAC发送失败、请求端累积3次重传（含背景流量），不等于热路径通信。

最终请求端编程32,768 B、0次擦除，完整8 MiB逐字节审核仅已授权App与8个4 KiB测试缓存扇区改变；提供端仅App修改。先前只读热试验也完成全片审核，App区外零变化。实验结束两端手动待命，已消费缓存请求端显式拒绝再次启动，不自动擦除，串口已释放。默认生产镜像无测试宏编译通过。详细版本更新见 [2027-01-01 更新说明](docs/kernel-update-20270101.md)，测试入口 [热调用只读基准](tests/wcode_hot/README.md)、[双板硬件冷缺页](tests/scope_cold/README.md)。

## 2027-01-01 更新：P2P 页交接、同节点多页与分层重试

该阶段先独立实现并验证，现随本次版本更新整合。**默认采用「先查回执，再决定是否重发整页」；保留原有三请求上限和独立 TRANSFER 确认。** 后两项实验开关能减少提交次数，但混合业务的尾延迟没有稳定改善。

### 具体改动与安全边界

1. **确认合并（可选）**：上一轮已让可信 TRANSFER 首片隐式确认 ACQUIRE，理想 4 KiB 交接从 7 帧降为 6 帧。本轮在双方协商 `p2p_taken_ack` 后，让完全匹配的 TAKEN 同时确认 TRANSFER，理想值从 **6 帧降为 5 帧**。目标完整重组、校验并发布新所有权与回执，且成功提交 TAKEN 后才省去独立确认；未协商、提交失败或需处理重复时保留原路径。源端校验双方会话、页代际、交接序号、冻结状态及所关联的发送票据；普通链路 ACK **不能**解冻或释放旧页。已有请求重试未完整发出时，确切旧回执只能取消匹配的重试，不能让它虚报送达。
2. **下一页提前准备（可选）**：`will_mem_peer_pipeline()` 只在静止状态切换；同一对端的等待上限可从 3 增至 4。提前准备元数据与可用位置，在发送额度恢复后轮转推进一页；不增加 4 KiB 载荷缓冲，RV32 新增 176 B 元数据。保留控制消息的发送保留位；同一对端仍只有一条分片消息在发送，**不假设单射频空口可以并行**。小样本抓取的 23 个相邻页提交间隔全部有其他本地提交或接收事件，不能把它们当作空闲信道。
3. **重试职责（默认）**：WCP 负责分片交付；WDSM 负责所有权未决，先发 `TAKEN_QUERY`。重复的 ACQUIRE 不重置退避计数；只有未确认原传输且已提交查询，又收到匹配申请时才重新提交冻结页。RPC 业务查询、TXN 持久决议及 Member 判活语义未放宽。丢回执并重复申请的同一主机故障序列中，完整页提交 **4→1** 次，查询 **6→3**；若原页数据全丢，仍通过一次查询和第二次整页提交完成交接。未知时保留原页冻结，不凭超时抢回所有权。

### 双 C61：同镜像对照

固定 HT20 72.2 Mbps、加密及原收发窗口。共 36 组、576 个批次、**1,344 次 4 KiB 所有权迁移**，双向逐字校验全部 5,505,024 B；混合负载发起 288 次真实分布式 SIGNAL。四种组合均实测；下表仅对比**两项可选开关均关 → 均开**（两边均有新重试逻辑），每格每种组合 32 个批次。时间为第一笔申请至本板最后一个迁移回调，单位为 ms，非空口时延。

| 每批页数 | 仅迁移 P50 | 仅迁移 P95 | 迁移 + SIGNAL P50 | 迁移 + SIGNAL P95 |
|---:|---:|---:|---:|---:|
| 1 | 22.707 → 22.163 | 54.307 → 35.564 | 26.667 → 28.223 | 41.720 → 59.377 |
| 2 | 45.965 → 43.955 | 78.845 → 66.302 | 50.416 → 50.081 | 86.899 → 85.127 |
| 4 | 90.420 → 89.138 | 130.333 → 119.750 | 94.686 → 95.178 | 131.274 → 142.221 |

相同 448 次迁移、相同负载组合下，底层成功提交 **3,442 → 3,070（−10.8%）**，但字节数 **2,038,443 → 2,069,953**，批量 RTO 计数 **22 → 53**，总重试 **187 → 202**。目标端省去 448 次独立终态确认；该指标不等于净节省 448 个空口帧。两组各提交 448 次整页，业务均正确；包含后台流量的 SDK 提交数不能当作物理帧数或信道时长。四页混合时 SIGNAL 的 P95 为 39.536 → 39.887 ms。**建议先保留实验开关，不用纯分页结果替代混合业务结论。**

### 最终 benchmark：原 Full20 的网络与 RAM 子集

两块已核验的 C61 实验板 在同一固定 PHY、启用两项实验开关下完成 **1,400/1,400** 个历史口径样本，两板均 PASS。下表单位为 ms；双向迁移的分位数由 200 个原始样本合并计算，使用历史报告的最近秩。

| 操作 | 样本 | 均值 | P50 | P95 |
|---|---:|---:|---:|---:|
| 4 KiB 所有权迁移（双向） | 200 | 19.702 | 18.775 | 24.720 |
| Fetch 4 B / 4 KiB | 各 200 | 12.751 / 18.738 | 11.891 / 17.224 | 17.070 / 24.628 |
| Apply 4 B / 4 KiB | 各 100 | 10.197 / 12.150 | 9.314 / 10.523 | 14.463 / 18.728 |
| 代码 RPC 4 B / 4 KiB | 各 200 | 14.285 / 19.721 | 13.158 / 18.779 | 19.420 / 25.822 |

另有本地 PSRAM 4 KiB 写/读各 100 个样本，每样本 32 次，均值 **37.400 / 33.529 µs/次**。历史独立双板迁移为均值 20.050 ms、P95 24.522 ms；本轮均值略低、P95 略高，测试板、固件、内存配置不同，不能归因为单项优化。代码 RPC 是返回字节的通信测试，**不是**实际执行或 Flash 冷装。

#### 16 KiB 代码页补测（已单独完成）

额外取得空白测试缓存的授权后，保留两板原 bootloader、分区和 NVS，仅刷 16 KiB 测试 App，实读双方 config=hardware=16384、512 个 MMU 表项，换实验板 B 为请求端、实验板 A 为提供端。固定 HT20 72.2 Mbps、传统兼容索引、每页有效 16,380 B、3 次 RPC（8,184 B 批窗口），执行历史同一计时边界的 cold/reopen/hot 各 3 组，不再重跑已验的网络样本及非必要跨页辅助试验。每组 hot 有 1,000 次真实代码页调用。独立严格报告两板及全部 9 个样本 PASS，因此本轮已覆盖 **1,409/1,409** 历史测量项（两套独立夹具，而非单次连续 benchmark）。

| 代码操作 | 历史均值 → 本轮均值 | 本轮 P50 / P95 | 变化 |
|---|---:|---:|---:|
| 16 KiB Cold | 148.267 → 135.896 ms | 138.646 / 139.366 ms | −8.3% |
| 16 KiB Reopen | 11.545 → 10.102 ms | 10.134 / 10.152 ms | −12.5% |
| Hot call | 13.931 → 19.436 µs/次 | 19.407 / 20.491 µs | +39.5% |

冷装各阶段均值：无线窗口（含重叠）97.439 ms、Flash 写 58.834 ms、擦除 9.226 ms、校验 9.613 ms、索引提交 14.760 ms；阶段存在重叠，不能相加。三次完整数据及函数返回正确；重开/热调用三组均证实未写擦。仅实验板 B 受限临时缓存实际擦除 **22 个 4 KiB 扇区**、编程 **74,412 B**，实验板 A **0/0**；比历史完整夹具 34 扇区/117,284 B 少，原因是省去辅助跨页验证，**不是**本轮算法的 Flash 磨损改善。历史板卡、角色、固件均有变化，且代码冷样本较少；特别是 hot 明显较慢，随后已在上方独立同镜像 A/B 定位和优化本地查找、映射热路径，不能直接归因为任一 WDSM 通信优化。

主机 ASan/UBSan 回归 **242/242**（含九节点断连、重复/丢失交接与恢复）。网络试验前后两板完整 8 MiB 核验，App 区外零字节改变。随后代码补测使用上述独立获授权缓存。补测最终两板再完整读取 8 MiB：实验板 B 仅 App 与许可范围内 22 个 4 KiB 缓存扇区变化，实验板 A 仅 App 变化，许可范围外零差异。复位后实验板 B 明确报告已消费缓存、手动待命且拒绝 RUN（不开机重跑），实验板 A 为手动 BENCH_READY；两个串口均已释放。复现入口：[双板批次与 SIGNAL](tests/page_pipeline/README.md)、[Full20 网络子集](tests/full20_portable/README.md)、[Full20 16 KiB 代码补测](tests/full20_code16/README.md)。

## 2027-01-01：短通信与分布式同步实验

该阶段先独立实现并验证短通信 Trace、低延迟调度及分布式同步；现随本次更新整合，相关实验开关的生产默认仍不变。

### 主要代码改动

- **通信 Trace 与短路径**：在 `will_net`、`will_wdsm` 和 [短通信测试](tests/short_latency/README.md) 增加应用提交、WCP 入队、ESP-NOW 提交/回调、对端 RX/分派、业务完成、响应及应用恢复的 T0–T9 采样，另记录 HMAC、信用等待、重传和有界应用动作。时间戳按 MCU 独立保存，不直接相减跨板绝对时间。试验将原有 8 次发送预算中的 1 次用于响应入队后的提前机会，并仅对有界控制动作临时提高任务优先级；不改变 PHY、发送窗口或鉴权。
- **分布式同步 `will_dsync`**：新增 [对象 home 状态机与 API](firmware/components/will_dsync/README.md)、可靠 `SYNC_OP`/`SYNC_RESULT`（44 B 规范编码）、事件 `signal` / `wait_after` 和 FIFO 互斥 `lock` / `trylock` / `unlock`，支持 `query` / `cancel`、代际及会话身份、幂等重放、fencing token 和 `UNKNOWN` 超时语义。通过 `will_runtime_post` 与单 owner 交互，等待只在独立应用任务；使用既有 runtime deadline，允许显式 WDSM 发布 marker 契约。
- **第二轮短确认优化**：同一新版本双方明确启用时，只有已成功入队的确定业务结果才合并原请求独立 ACK；请求端完整验证对端、会话、对象、请求身份、原操作与业务结果，匹配已发送票据后确认。响应本身仍独立可靠，排队通知、不确定结果及未启用对端保留显式 ACK。同步模块须显式设置 `will_runtime_config_t.enable_sync`；`will_dsync_short_ack` 默认关闭，Trace 与提前发送属于测试构建，普通应用优先级不变。

### 双 C61 实测

固定 HT20 72.2 Mbps、加密及原有收发窗口；下表为同一各自实验固件内的有 Trace 对照，单位 ms，不合并不同轮的分位数。

| 操作（基线 → 候选） | P50 | P95 |
| --- | ---: | ---: |
| 4 B Fetch 正向 / 反向（各方向每模式 64 笔） | 13.258→8.490 / 13.205→9.008 | 24.722→22.373 / 22.271→17.944 |
| 4 B 可靠 ECHO 正向 / 反向（各方向每模式 64 笔，非实际锁） | 12.116→7.343 / 12.042→6.795 | 23.388→16.608 / 23.306→16.155 |
| 真实同步 SIGNAL（显式 ACK → 短 ACK，每模式 128 笔） | 13.320→11.620 | 43.430→40.568 |
| 真实同步 LOCK（无争用，每模式 128 笔） | 14.893→10.179 | 55.654→36.112 |
| 真实同步 UNLOCK（每模式 128 笔） | 13.264→11.193 | 46.086→44.747 |

早期 4 B Fetch 关闭 Trace 环写时复现均值 13.722 ms。真实同步第一轮显式 ACK 的应用任务优先级2→6对照中，已校验结果到有界应用动作的 P50 约 3.3→0.09 ms，但部分 P95 恶化，不应全局提权。第二轮同优先级短 ACK 观察窗两端 SDK/WCP 提交合计 1746→1323（−24.2%，含后台控制，不等于真实空口帧数）；超时重发计数 95→73，SIGNAL 单项反增。实际同步尾延迟仍较长，不能承诺硬实时。

### 验证范围与限制

- 短通信 4064/4064 实机操作通过；最终同步两轮 1536/1536 性能调用成功、57/57 语义检查符合预期（包含应有的 BUSY、UNKNOWN、OWNERDEAD、STALE），最终主机回归 229/229（包括 ASan/UBSan 与九节点模拟）。[同步双板测试](tests/dsync/README.md) 覆盖事件先等后发/先发后等、重复提交、FIFO 竞争、真实 WDSM 双向发布读取、已提交回复丢失注入、超时后查询及取消、持锁节点与 home 实际重启。两板仅更新测试 App，实验结束完整 Flash 审计范围外无差异，手动待命。
- 互斥不强抢失联节点的锁，不自动恢复旧代际；应用需先完成 WDSM 发布，下一持有者按 marker 获取相应数据，锁本身不提供跨页原子一致性。当前是实机 FreeRTOS 应用任务同步，尚未验证真实远端 `will_dthread` offload、三板以上竞争及混合大页负载。完整同步 Trace 定位、短 RTO/ACK 调度细化、会话 HMAC 句柄复用和长期等待停放是下一步研究方向，**尚未实现**。

## 最新更新（2026-12-31）

[综合内核版本介绍与双 C61 Benchmark](docs/kernel-update-20261231.md)：集成实验性 4 KiB 透明内存与 16 KiB 硬件代码缺页、同址 backing、Footer v3 缓存。双板真实代码冷装与完整重开耗时下降，主机回归 222/222 通过。新 guard 与 Footer **仍为 opt-in 实验，生产默认不变**。复现与硬件授权条件见 [综合测试](docs/kernel-wcode-bench.md) 和 [Footer 实验](docs/footer-backend-experimental.md)。

## 透明内存与 Footer 更新

[C61 256页透明内存与 Footer v3 双板实测及默认配置](docs/kernel-stage2.md)：
真实1 MiB同址PSRAM、3个动态PMA授权、L1/L2/L3多页及复制兼容、64槽Footer
与安全延迟空槽核验。支持的C61 P2P/16KiB新部署默认相应后端，旧布局、
旧代码包及不支持配置有明确回退；请勿盲刷在用板分区表。

## 功能与状态

| 能力 | 当前实现 |
| --- | --- |
| 网络 | 可靠单播、加密与认证、重传、分片、去重、优先级调度、ACK/NACK 聚合 |
| 成员与一致性 | 会话启动代次、任期/视图检查、差量 VIEW、全员或可选严格多数（Quorum）就绪策略 |
| 分布式内存 | 默认 256 × 4 KiB 全局逻辑页；每节点 1 MiB PSRAM 后备池。普通模式使用四个 64 KiB 软件驻留段；支持的 C61 P2P 透明模式使用同址页池和三个动态 PMA 授权；逐页独占迁移与只读 Fetch |
| 并发 | 不同页最多 3 笔所有权事务；每节点 3 条 Fetch 和 2 个目录请求槽；同对端控制消息合批 |
| 持久化 | 领导者的归属目录采用 NVS 增量 WAL、组提交和双槽快照；可恢复目录，不保存 RAM 中的业务数据 |
| 分布式代码 | 函数 ID、依赖闭包、ELF32/RV32 离线解析与重定位、校验、缓存和分页请求 |
| 分布式线程 | [按注册函数指针远端 create/join](docs/remote-threads.md)，按值或 WDSM 引用/只读快照返回；兼容原 v1 服务 |
| 运行时与遥测 | 生命周期与事件驱动调度，串口输出迁移、提交、重传、RPC 等指标 |

**边界：** 当前 WDSM 托管对象同页独占写，不支持多个节点同时写同一页的不同字节；Fetch 返回只读副本。Quorum 仍要求领导者在线，任期领导者接口不是自动选主协议；唯一持有者断电后 RAM 数据丢失，无数据副本或自动故障转移。支持的 C61 16 KiB 受控代码取指及 P2P 透明数据路径已有双板实测，仍限制为单受控应用 worker，不是任意线程隔离、通用动态执行或 DMA 隔离；其他固定地址 PMA/Buddy 实验独立保留。常规主机回归、交叉编译与指定双板负载通过；规模化部署、多 worker 和物理掉电恢复尚待独立验证。

详见 [256 页与四段驻留](docs/memory-pool.md)、[内存模型](docs/memory-model.md)、[运行时](docs/runtime.md) 和 [实施状态](docs/implementation-status.md)。

## 系统架构

```mermaid
flowchart TD
    APP["应用 / FreeRTOS 任务"] --> RT["will_runtime · 生命周期与事件调度"]
    RT --> DSM["will_wdsm · 共享内存"]
    RT --> CODE["will_wcode · 代码"]
    RT --> TH["will_dthread · 远程线程"]
    DSM --> ADDR["will_gaddr · 全局地址"]
    ADDR --> TXN["will_txn · 事务 / WAL"]
    TXN --> MEM["will_member · 任期 / 视图"]
    DSM --> RPC["will_rpc · 请求 / 重放"]
    CODE --> RPC
    TH --> RPC
    RPC --> NET["will_net / will_protocol · WCP v8"]
    MEM --> NET
    NET --> RADIO["ESP-NOW · 单共享无线信道"]
```

这是逻辑层次示意图，并非逐条 CMake 依赖图。本地资源与平台支持由 `will_common`、`will_kernel`、`will_port`、`will_sched`、`will_mm`、`will_mmu` 提供；`will_telemetry` 汇总运行指标。详细入口见 [组件索引](firmware/components/README.md)。

页面迁移由领导者协调冻结、投票、授权；旧持有者直接向新持有者发送数据，目标确认完整后领导者持久化新目录并发布决议。读取副本无需迁移所有权。不同页可以同时推进协议，但单无线信道的物理发送仍然串行。

## 仓库结构

```text
WillOS/
├── config/                # 唯一配置定义、构建预设、分区和私密配置模板
├── firmware/
│   ├── main/              # app_main、节点部署配置和应用钩子
│   ├── components/        # 分层 ESP-IDF 组件
│   ├── patches/           # 独立实验所需 SDK 补丁
│   ├── sdkconfig.defaults # config/ 中预设的兼容镜像
│   └── sdkconfig.cluster  # 同上，集群回归预设
├── tests/
│   ├── wcp/               # 主机 CTest、故障注入、板级例程、基准、ELF 样本
│   ├── code/              # XIP / WCODE 取指与分页独立实验
│   └── pma/               # PMA 保护、缺页、回环与日志验证实验
├── tools/willpack/        # Python 代码目录和分页镜像打包工具
└── docs/
    ├── wcp/               # 协议、约束、实机实验记录
    └── archive/planning/  # 历史规划（非当前实现规格）
```

开发约定见 [工程与命名规范](docs/工程目录结构规范.md)。

## 快速开始

### 1. 准备环境

建议使用 Linux 或 Windows WSL2（Ubuntu），以官方稳定版 **ESP-IDF v6.1.1**（tag 对应提交 `051e4c4eb20346e043cdd47bc388fde75ff8af63`）及其 ESP32-C61 目标工具链 GCC 15.2.0（Espressif esp-15.2.0_20251204）为当前构建基线。固件工程要求 CMake ≥ 3.22.1；建议 Python 3.12。主机测试另外需要 GCC、OpenSSL 开发库和构建工具。Ubuntu 示例：

```bash
sudo apt install git build-essential cmake python3 libssl-dev
git clone --branch willos-network-update https://github.com/LieWill/WillOS.git
cd WillOS
# 独立副本，不修改已安装 SDK；路径须不存在。
tools/prepare-c61-sdk.sh ~/esp/esp-idf-v6.1.1 ~/esp/esp-idf-v6.1.1-willos
. ~/esp/esp-idf-v6.1.1-willos/export.sh
idf.py --version
riscv32-esp-elf-gcc --version
```

SDK 安装参考 [v6.1.1 官方发布](https://github.com/espressif/esp-idf/releases/tag/v6.1.1) 和 [ESP32-C61 官方入门指南](https://docs.espressif.com/projects/esp-idf/en/v6.1.1/esp32c61/get-started/index.html)。安装完整发布包（含子模块）和匹配工具链。默认 C61 16 KiB 真实硬件缺页需要脚本安装的三个补丁；只编译 64 KiB 软件桩回退时可使用原 SDK。缺少相符的 MMU/trap 补丁时禁止生成默认固件。

开发配置统一维护在 [config/](config/README.md)：Kconfig 定义、所有项目 sdkconfig 预设、分区表、公开模板及按节点的私密头配置。常用设置集中在 `config/profiles/firmware/`；旧路径的 SDKCONFIG_DEFAULTS 参数仍兼容。修改公开配置后运行 `python config/sync_legacy.py --sync` 并检查差异。

以下命令均在仓库根目录执行。构建目录放在仓库外，避免提交本地配置和固件产物。从 v5.5.4 迁移时使用新的构建目录和 sdkconfig，不要复用旧版 CMakeCache 或生成文件。

### 2. 运行主机回归

```bash
cmake -S tests/wcp -B /tmp/willos-host -DCMAKE_BUILD_TYPE=Debug
cmake --build /tmp/willos-host -j
ctest --test-dir /tmp/willos-host --output-on-failure
```

默认启用 ASan 和 UBSan。激活 ESP-IDF 工具链后 CMake 可找到 `riscv32-esp-elf-gcc`，加入真实 RV32 ELF 重定位测试。无该工具链时不运行这一项，不等于完整回归。当前基线的测试范围和通过数量见[阶段2验收](docs/kernel-stage2.md#最终验收)。单项测试名称可用 `ctest --test-dir /tmp/willos-host -N` 查看。

### 3. 构建并运行默认本地固件

```bash
idf.py -C firmware -B /tmp/willos-local-idf611 -D SDKCONFIG=/tmp/willos-local-idf611/sdkconfig build

```

默认目标为 ESP32-C61、8 MB Flash，WCODE 默认 16 KiB 硬件 MMU + 共享保护页异常恢复（真实 `mcause=2`）；WCP 默认关闭，普通 WDSM 软件页仍为 4 KiB × 256，PHY 保持 HT20 72.2 Mbps。没有注册代码 manifest 的本地固件不会初始化保护页或代码缓存。生成的 16 KiB manifest 默认为 0x42780000–0x427fffff，64 KiB 旧 manifest 必须重新打包到新的目录。

**部署前务必备份。** 新装默认分区表含 `will_trap16`（0x2ec000、16 KiB）、`will_code16`（0x400000、1 MiB，旧索引）及新增独立 `will_code_footer`（0x700000、1 MiB，仅新装）。旧 `will_trap` / `will_code` 保留，不重解释旧缓存。旧板 App-only 更新保留实板分区表；缺少专用 Footer 区或旧包按受检旧索引回退。若已有分区/用户数据覆盖新区域、或设备仍使用旧分区表，不要直接执行 `flash` 或整片擦除；需核对并明确迁移，统一升级全组。详见 [硬件缺页/回退](docs/wcode/mmu16.md)。

需要回退透明数据造成的布局或 Footer 后端时，使用[独立的 16 KiB ordinary P2P/旧索引覆盖](config/README.md#16-kib-后端选择与回退)。需要回退硬件换页本身时，在全新构建目录将最后一个 defaults 改为 `sdkconfig.mmu16`（真实 16 KiB、软件桩）、`sdkconfig.wcode64trap`（64 KiB 共享保护页）、或 `sdkconfig.wcode64`（64 KiB 软件桩）；64 KiB 打包需显式 `--page-size 65536`。

若只需复现集群交叉编译（不烧录、不需要实际无线密钥），可使用独立的 [sdkconfig.cluster](config/profiles/firmware/sdkconfig.cluster)：

```bash
idf.py -C firmware -B /tmp/willos-cluster-check-idf611 \
    -D SDKCONFIG=/tmp/willos-cluster-check-idf611/sdkconfig \
    -D 'SDKCONFIG_DEFAULTS=../config/profiles/firmware/sdkconfig.defaults;../config/profiles/firmware/sdkconfig.cluster' build
```

该配置启用 WCP、集群、Quorum 和 100 ms 遥测，不改变普通固件的默认配置。完整官方 SDK 已安装且不使用外部组件时，若组件 Registry 网络检查阻塞，可临时设置 `IDF_COMPONENT_MANAGER=0` 后构建。

### 4. 配置集群（2–8 节点）

```bash
# 保留已有本地配置。若旧 firmware/main/wcp_local_profile.h 已存在，继续用旧路径，不创建第二份。
if [ ! -f firmware/main/wcp_local_profile.h ] && [ ! -f config/local/firmware/main/wcp_local_profile.h ]; then
    mkdir -p config/local/firmware/main
    cp config/templates/firmware/main/wcp_local_profile.h.example config/local/firmware/main/wcp_local_profile.h
fi
idf.py -C firmware -B /tmp/willos-cluster-idf611 -D SDKCONFIG=/tmp/willos-cluster-idf611/sdkconfig menuconfig
```

在 **WillOS WCP** 菜单中：

| Kconfig | 配置 |
| --- | --- |
| `WILL_WCP_ENABLE`、`WILL_CLUSTER_ENABLE` | 两项必须开启 |
| `WILL_MASTER_ID` | 全组一致的领导者 ID（1–8） |
| `WILL_ROSTER` | 全组一致的成员位图，如 2/4/8 节点对应 `0x03` / `0x0f` / `0xff` |
| `WILL_PAGE_SIZE` | 同组一致，默认 4096 B |
| `WILL_WDSM_PEER_PAGES`、`WILL_WDSM_TRANSPARENT_PAGES` | P2P 启用后，支持的 C61 配置默认透明；全组必须一致（layout7/共同 VA），普通 P2P 回退显式关闭透明 |
| `WILL_WDSM_TRANSPARENT_BASE` | 默认 `0x42100000`，每节点真实自然对齐分配均须匹配；失败不隐性切换 |
| `WILL_WCODE_FOOTER_CACHE`、`WILL_WCODE_FOOTER_LAZY_SCAN` | 支持的 16 KiB 配置默认开启；可信 wrapper 与专用区具备才选 Footer，lazy 可独立关闭 |
| `WILL_MEMBER_QUORUM` | 可选，默认全员同步；开启后允许含领导者的严格多数服务 |
| `WILL_TELEMETRY_PERIOD_MS` | 0 禁用；例如 100 表示最短 100 ms 采样间隔 |

逐板编辑 `config/local/firmware/main/wcp_local_profile.h`（或已有的旧私有头）。模板只是普通 WCP 占位配置，**不能直接用于安全集群**：

- `local_wcp.local_id` 唯一，`secure = true`；为其他每台板配置真实 STA MAC、ID、`encrypted = true` 和 16 字节 LMK，每对设备使用独立、两端一致的密钥。
- `local_radio.channel` 全组一致，并配置实际 16 字节 PMK。生产默认 **802.11n HT20 MCS7 SGI，固定 72.2/72.2 Mbps**（2.4 GHz、20 MHz 信道带宽、0.4 µs 短保护间隔）；P0/数据提交窗口仍为 2/4。该默认适用于所有配对节点数及所配置的合法主信道，单播启动/重连、认证广播及各 lane 使用同一 PHY，不逐帧改速，也不再因单对端自动启用 HT40。生产启动日志应显示 `ESP-NOW PHY control=72.2 Mbps data=72.2 Mbps windows=2/4 mode=fixed`。
- 混合设备或弱信号场景显式开启 **WillOS ESP-NOW transport → WILL_NET_EXPLICIT_PHY_PROFILE**，可选固定24/24（3/3）、54/54（4/4）、6/6（2/2），或旧分层6/24（2/3）。固定HT20选6/6；历史HT40仅显式5/5、主信道6。已有非零 `.profile.control.phy` / `.profile.data.phy` 或 `custom_rate` 继续优先；未显式启用的旧生成 sdkconfig PHY 值不覆盖新生产默认。不自动降速，需全组统一选择。新默认依据 [2026-12-29 双 C61 三组实测](docs/benchmarks/c61-20261229/README.md)：完整54/72.2 Mbps ABBA 中72.2两轮页迁移尾延迟更稳定，HE20三档未显示更强的综合内存表现；54最后一轮长尾、非同期历史对照及双板规模限制因果解释。当时仅更改正式配置与文档，后续版本的构建及实测见阶段2。
- 固定HT20生产默认启用**回调信用事件等待**。所选 lane 确实阻塞且有发送完成回调/看门狗保障时，不重复编码、认证或空转等待；仍处理所有真实期限。ACK/WINDOW/成员/取消等内部控制优先，但连续4帧后尝试应用消息；应用 P0/P1/P2 保持4:2:1，所有权协商继续走P0，保留公平与协议屏障。启动还应显示 `WCP credit_event=on multi_rto=off priority=control+4:2:1`。如需回退，开启 `CONFIG_WILL_NET_LEGACY_CREDIT_POLL=y`；split/custom/lease及其他显式固定速率默认不改变既有等待策略（兼容固定速可显式请求）。多片自适应RTO、额外ACK插队及静态grace保持可选。历史固定24信用事件的验证见 [WCP 历史策略摘要](docs/benchmarks/c61-20261228/wcp-default-policy.md)。
- 每块板的配置不同，逐板重新构建、烧录，保留 NVS。私有配置头由 Git 忽略，不提交密钥。

```bash
idf.py -C firmware -B /tmp/willos-cluster-idf611 -D SDKCONFIG=/tmp/willos-cluster-idf611/sdkconfig build
idf.py -C firmware -B /tmp/willos-cluster-idf611 -D SDKCONFIG=/tmp/willos-cluster-idf611/sdkconfig -p /dev/ttyACM0 flash monitor
```

对应日志从 `SYNCHRONIZING` 进入 `ACTIVE`；成员状态失效会重新同步。启用遥测后出现 `will_v2,...` CSV 行（迁移、存储提交、清零、重传、RPC 等）。详见 [遥测字段](firmware/components/will_telemetry/README.md)。先用 [硬件功能自测](tests/wcp/esp32c61/README.md) 获取每板 STA MAC、核对安全配置、PASS/FAIL 及 `BENCH_CLUSTER` / `BENCH_RUNTIME` 流程，再部署应用。

### 5. 开发应用

在 `firmware/main` 注册应用代码（同步更新其 CMakeLists.txt），实现已有的弱符号钩子 `will_app_runtime_configure` 和 `will_app_runtime_tick`。通过 `will_runtime_memory` 获取 WDSM 服务：

- `will_mem_alloc` / `will_mem_free`：创建、回收逻辑页对象。
- `will_mem_acquire`：将完整对象的独占所有权迁到本机。
- `will_mem_read` / `will_mem_write`：持有者本地访问。
- `will_mem_fetch`：读取远端范围的只读副本，不迁移所有权。

异步 API 的返回成功表示受理，不表示完成，以回调结果为准；超时后检查目录/原请求结果。应用工作任务用 `will_runtime_post` 向服务任务投递操作。具体调用上下文、代次语义和示例见 [WDSM 文档](docs/memory-model.md) 与 [运行时文档](docs/runtime.md)。

## 双 C61 实机性能

[最新 PHY 选型与完整 ABBA 实测](docs/benchmarks/c61-20261229/README.md) 包含20 MHz六档迁移、54/HT20 72.2完整基准及HE20三档网络阶段；结果来自正式代码 b579fdd 的隔离探针，不是默认配置更新后的新复测。历史 v8 全量与资源限制见 [2026-12-28 性能报告](docs/benchmarks/c61-20261228/performance-v8.md)，其他记录见 [基准索引](docs/benchmarks/README.md)。

## 单无线信道模拟结果

WCP v8 对协调者迁出增加预暂存和 PREPARE 与数据合并，沿用 v7 的第三方迁移规则。普通页池先由目标预留，领导者再以源的 PREPARE 一并授权复制。所有参与者仍需投票，目标 READY 和成功持久化后才转权。与 `e957774` 在相同模拟器比较，第三方 4 KiB 迁移完成时间从 45 降至 40 ms（排空帧 45→43），混合 96 KiB 从 369 降至 362 ms（246→240 帧）。不是无线实测。[分配、迁移与测量细节](docs/memory-model.md#页选择与迁移开销)。

以下为历史 v6 对比：相同 8 节点模型、3 次 4 KiB 迁移及 21 次 4 KiB Fetch 两版均验证 96 KiB 数据正确。WCP v6 相比基线 `a4610a1`：

| 指标 | v5 基线 | v6 |
| --- | ---: | ---: |
| 总帧数（含队列排空） | 346 | 246 |
| 业务完成时间 | 467 ms | 369 ms |
| 全队列排空时间 | 481 ms | 371 ms |
| 重传次数 | 17 | 5 |
| 有效吞吐量 | 205.57 KiB/s | 260.16 KiB/s |

模型固定 6 Mbps、1470 B 帧预算、每帧 0.2 ms 额外时间并按 1 ms 取整，单信道无碰撞，未模拟真实 MAC 退避、射频传播和 Flash 时延。**这些是虚拟时间，不是实板无线速率。** 业务完成时间下降 21.0%，总帧数下降 28.9%；无争用单次读取/迁移的模拟时延未减少。复现：

```bash
ctest --test-dir /tmp/willos-host -R 'wcp_serial_(single_fetch|single_move|pressure|runtime_pressure)$' -V
```

协议批处理保留必要的冻结、投票、授权、READY、WAL 提交及最终决议。更多数据和假设见 [实施状态](docs/implementation-status.md) 与 [主机测试说明](tests/wcp/README.md)。

## 升级和文档

普通固件工具链已由 ESP-IDF v5.5.4 迁至 v6.1.1。此次 SDK 迁移保留 WillOS WCP v6 线格式和目录 WAL 格式；带有旧 NVS 加密部署的设备应核对并保留原密钥保护方案（IDF v6 对部分支持 HMAC 的 SoC 修改了默认 NVS 加密方案）。大版本升级时应重新构建完整的引导程序、分区表和应用，实际升级前备份应用数据和配置，不跨版本直接复用旧构建产物。

当前 WCP v8 与 v7 线格式不兼容，**全集群须协调升级**。WAL 持久化结构保留，但透明布局7与旧布局6即使同 VA 也不能混用；历史目录升级及恢复限制见 [事务存储说明](firmware/components/will_txn/README.md)。升级前备份应用数据，保留配置与 NVS 启动代次，不直接清空 NVS 或单独混用旧固件。

| 主题 | 文档 |
| --- | --- |
| 通信、帧格式、安全和状态机 | [WCP 协议](docs/wcp/protocol_spec.md) · [配置约束](docs/wcp/protocol_constraints.md) |
| 地址空间、WDSM 与数据一致性 | [内存模型](docs/memory-model.md) · [地址与 PMA 实验](docs/vmem.md) · [C61 Buddy 双板实测](docs/c61-buddy-lab.md) |
| 函数目录、ELF、分页加载 | [代码加载](docs/code-loading.md) · [分页实验](docs/code-paging.md) · [WCODE 例程](tests/wcp/wcode/README.md) · [WCP 与 WCODE Flash V3](docs/wcp/flash-v3.md) |
| 固件生命周期、模块与应用 | [运行时](docs/runtime.md) · [组件索引](firmware/components/README.md) |
| 主机回归、板级实验与实测计划 | [测试说明](tests/wcp/README.md) · [实机基准模板](docs/wcp/benchmark_report.md) |
| 透明内存与 Footer 阶段 2（当前受控默认） | [实现和实测](docs/kernel-stage2.md) · [双板复现实验](tests/transparent_full/README.md) · [Footer 部署](docs/footer-production.md) |
| 透明内存阶段 1（历史独立探针） | [实施与单板探针操作说明](docs/transparent-stage1.md) |
| 开发进度与历史方案 | [实施状态](docs/implementation-status.md) · [历史规划](docs/archive/planning/README.md) |
