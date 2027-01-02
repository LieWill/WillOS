# 2027-01-03：WDSM 回执释放事件唤醒与三C61实机验证

## 根因与最小修复
多节点轮换时，历史已广播但未单播确认的 TAKEN 回执占用有限 PEER_RECEIPTS（6槽）。p_stage()满时安排旧回执的可靠确认；p_wait_poll()已设置原100ms retry，旧 p_ack_done()成功清空回执后未促使实际等待者提前再检查。新策略仅在正常WCP已认证、对应尚存回执ticket成功回调实际释放容量时，按最早提交ID提前一次尚未发送、曾受回执压力且未过截止的wait。仍在owner正常轮询，重新核对全部既有租约、代际、路由、session、所有权、容量条件。失败/取消/超时、重复或无关通知不释放/唤醒。保留6个回执槽和原100ms兜底，不修改wire、认证/冻结/所有权与RTO，不增加页缓冲。

设置 CONFIG_WILL_WDSM_RECEIPT_WAKE=y 可选择开启（中央Kconfig，默认n）；owner任务可在无active wait/send/retire时调用 will_mem_peer_receipt_wake() 切换，历史已广播回执仍保留。不改变其他WCP候选。实验mode0与mode16同固件。

## 验证范围与计时口径
用COM8/11/17三块真实ESP32-C61、同镜像固定HT20 72.2Mbps、20MHz信道6、ESP-NOW CCMP与WCP认证，WCP窗口2/4，4KiB RAM数据页。先核验完整8MiB均同上轮审计，App-only安装和逐板验证相同944336B镜像；不写引导/分区/NVS/eFuse/代码缓存。启动仍错开700ms。先42批/132页smoke，再正式6组相同ABBA区块每臂50批（600批、2000页），再12个独立Trace个案（12页）；总654个完成批、2144个实际4KiB页，所有业务1024字核验及全体唯一所有权观测通过。主机ASan/UBSan完整284/284（含6项专项与9节点），离线runner 7/7。无课题外Flash/透明PMA/代码页测试。

批时间是目标MCU的本地begin至各目标完成最大值，不含host串口编排；比较同工况的等效吞吐（页数×4KiB/本地最大时间），不是同步RF吞吐。每页为目标本机acquire elapsed。P95 nearest-rank，50批/臂。同批前后软件计数包含维护/反馈，不等同实际MAC空口帧。receipt_waits/wakes只在新策略启用时统计，等待是压力命中次数而非唯一请求数。

| 工况 | 批均值ms 旧→新 | P50ms | P95ms | 等效KiB/s | WCP重传 | 受阻/唤醒(新) | ABBA均值改善区块 |
|---|---:|---:|---:|---:|---:|---:|---:|
| 轮换单页（第三板在线空闲） | 124.709→56.398 | 127.308→54.064 | 156.943→108.829 | 32.07→70.92 | 2→10 | 47/47 | 5/5 |
| 固定同一单对（第三板在线空闲） | 51.005→49.450 | 39.324→40.234 | 111.382→88.609 | 78.42→80.89 | 20→10 | 0/0 | 2/5 |
| 三节点环，每目标2页（共6页） | 208.436→148.231 | 205.274→138.770 | 255.306→211.692 | 115.14→161.91 | 150→117 | 267/267 | 5/5 |
| 单源→两目标（共4页） | 219.897→157.325 | 223.292→153.940 | 322.407→204.634 | 72.76→101.70 | 203→152 | 182/182 | 5/5 |
| 三节点6页+SIGNAL/LOCK/UNLOCK | 235.324→231.864 | 230.144→211.366 | 308.261→399.200 | 101.99→103.51 | 316→362 | 267/250 | 3/5 |
| 两源→单目标（共2页） | 150.673→76.703 | 141.512→63.852 | 189.801→146.871 | 53.10→104.30 | 69→68 | 99/98 | 5/5 |

正式600批计数：auth拒绝、MAC失败与RX drop均0。Event模式实测862次回执容量等待、844次释放触发，4个持续跨owner页负载全部5/5 ABBA块均值改善。单页轮换实际页elapsed 121.309→52.940ms（批均值下降54.8%），固定链路实际页47.412→46.056ms；固定工况0唤醒，未触发则路径保持。主机构造自然6回执占用的双等待：正常模拟OFF 148/140→ON 68/60ms，15ms真实反馈延迟OFF 148/140→ON 140/78ms；无压力及阻断超时无唤醒，exact callback、数据、原source冻结保证通过。这些是主机模拟，非无线时延。

## 直接实机Trace闭环
12个正常单页轮换探针各臂6，其中各4次回执压力事件，1023条事件记录、零溢出。以各目标MCU自己的BENCH时戳为零点，旧TAKEN ACK RX→新ACQUIRE入队：

| 模式 | 4次ACK→入队 ms | 平均空等 ms | 新ACQUIRE入队均值 ms |
|---|---:|---:|---:|
| Legacy | 68.077 / 91.636 / 93.358 / 91.230 | 86.075 | 100.981 |
| Event | 2.512 / 2.360 / 2.634 / 2.283 | 2.447 | 12.271 |

实测ACK后的额外空等从86.075ms降至2.447ms（−97.2%）；Event4次受压力探针各1次唤醒，未受压力的各2次直接入队约1.3–1.5ms。没有跨MCU时钟相减。100ms空等确为回执等待而非空口传输。

## 决策：保留可选，暂不全局默认
混合6页+短控工况平均仅降1.5%，P95 308.261→399.200ms（+29.5%），SIGNAL/LOCK/UNLOCK实际平均35.478/43.126/40.649→40.763/50.798/67.543ms，混合5块仅3块均值改善，可能受释放后更密集页请求与控制面共享信道影响；未单独证明根因，不加入未测试的优先级机制。页面吞吐为主场景可显式开启；短控实时性敏感保持默认原模式。该机制未扩大槽或窗口；x86_64主机结构体 peer_pages_t +72B（6个ACK上下文指针与统计/对齐），ESP平台对象位于PSRAM，实际结构增量随指针宽度/布局而异。

数据：receipt-wake-cohorts.csv、receipt-wake-trace.csv；本机实测目录 bench-3c61-receipt-20270103 的 smoke/formal/trace 含原始summary及脱敏串口记录。上轮三个模块及所有基准留存；未提交/推送。完整Flash审计与手动待机核对另存于同目录。

Production ESP-IDF v6.1.1 default-n and explicit-y builds both PASS; production app was not flashed. Final 8 MiB comparison on each of the three boards changed 229 sectors only within App [0x10000,0xf7000), zero non-App changes, boot/partition/NVS guard byte-identical; all three returned ST READY manual=1 flash=none. Final host regressions after central config addition: 284/284 PASS. Min observed free heap internal 38028 B, PSRAM 785636 B (high-water observations, not isolated overhead).
