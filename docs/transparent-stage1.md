# 透明分布式内存 / WCODE：阶段 1 实现与验证

基线：`f8927e89e9caa4570a65ca36fef682ad4ce77058`，分支 `willos-network-update`。目标：先做 32 个 16 KiB 代码 VP 下的安全 4 KiB 数据授权，再决定 256 VP 和动态发布。此次工作只在云端独立克隆完成；没有接触本机、连接设备或写入任何真实 Flash。

## 1. 实际改动及边界

| 计划 | 此次交付 | 未完成/不能宣称 |
|---|---|---|
| M1 页池后备与 P2P | `will_page_pool` 统一应用别名、撤权、私有冻结读、暂存写；源 freeze 在 CRC/提交 WCP TX 前，目标完整校验后才写入未发布槽。锁、释放、冲突撤销别名 | ESP 仍为旧服务私有后备；尚无固定 PSRAM 窗口的生产后端，不开放 peer 裸指针 |
| M2 单板探针 | 隔离工程 `tests/transparent`，实际 16 KiB 配置、4 个 4 KiB 子页、允许与拒绝地址交错，8/16/32 位边界读写、原 store 精确重试、PMA/PMP/VA 预算 | 必须实机 RUN 后才能确认 C61 PMA 优先级、精确恢复、普通映射与保护可共存；本轮未测 |
| M3 数据透明闭环 | Linux 实际 `memfd/mmap/mprotect`，每个节点 1 MiB 独立进程内后备和受保护别名；CPU fault 停放受控线程，网络 owner 调用既有 WDSM/P2P，再恢复原指令；旧源/冻结/锁定/陈旧代次不能继续读 | 不是 ESP 硬件异常，也不是相同数值跨节点 VA 或完整 pthread 远端代码 + 数据嵌套异常；普通 SPI/Flash 操作路径不变 |
| F1 Footer | `will_wcode/footer.h` 实验原语：128 B 尾元数据、最后 commit、物理 padding/guard 读回、规范整页补零摘要（catalog 有效字节域不变）；30 次 NOR 写中断模型 | 未替换正式集中索引，尚无 64 槽扫描/淘汰/映射整合与物理掉电 A/B；仅实验原语，默认不调用 |
| C1、C2、M4 | 保留 32 VP、原静态清单、一个 WCODE worker；保存实际布局测量入口 | 256 VP 布局、动态签名清单、版本同存与多 worker 不实现为默认。必须先通过 M2/M3 实机门槛及资源审计；没有用宿主模拟代替 |

重要说明：`will_mem_enable_peer_guarded` 只在 Linux 主机返回成功，ESP 明确返回 false。其应用地址与真实逻辑地址的数字不相等；同进程内不同虚拟节点必须使用不同宿主地址。只能用受控单 worker 测试；指针不携带代次，绑定引用与应用生命周期必须由调用方管理。释放之前退出所有应用作用域。没有通用 SIGSEGV 处理器安装进生产库，测试专用信号入口使用管道停放线程，网络在 owner task 继续，信号上下文本身不执行 Wi-Fi、Flash 或分配。没有新增 wire 格式、改动 PHY、lease、旧 Provider 常量或默认 sdkconfig。

为避免误读，“主机 4/9 节点”表示真实 WCP 协议及状态机运行于 Linux 仿真时钟和模拟 RF 队列。没有九板实测。普通 pooled P2P 的最小变更不会增加额外帧，WCP 发送接口自身将冻结内容同步复制到独立 TX 缓冲，源原数据保持不可变直到匹配收据。只有本地应用授权/重授权才打开模拟别名。锁恢复不直接授权，下次缺页需重新检查。

## 2. 本次实际测试结果（云端）

| 测试 | 结果 | 验证的内容 |
|---|---|---|
| 最终主机回归 | **220/220 PASS**，279.31 s（云端并行任务下墙钟） | GNU C 14.2、OpenSSL 3.5.10、ASan/UBSan；包含官方 RV32 15.2 工具链的 ELF 和离线 pack 测试。运行时设置 ASAN_OPTIONS=detect_leaks=0，未独立执行 LSan。 |
| 九成员协议仿真 | **33/33 PASS**，含 8 个随机种子及第九节点 guarded 迁移 | 重复、断线、冻结、丢包、串行竞争、重启、ABA/serial、租约、冲突等既有回归。 |
| 新真实主机缺页场景 | 4 节点、9 节点各 1/1 PASS | 两种场景各实际 3 次应用访问故障，A→B→A 后 1024 项完全匹配，sum=1047552；ACK 丢失/源隔离、锁定、旧代次/越界拒绝。 |
| 新 Footer NOR 模型 | 1/1 PASS（30 次中断子用例另有边界/损坏） | 3 次写入的提交阶段模拟各 10 个截断；错误位置、非法长度、guard 与 CRC 损坏、重复安装。 |
| C61 默认固件 | PASS，275,952 B App | ESP-IDF v6.1.1 + 三补丁，esptool 读回 App descriptor：8 MB Flash，MMU page size 16 KB。 |
| C61 九成员 P2P 开启固件 | PASS，921,936 B App | roster 0x1ff、WILL_CLUSTER_NINE / WILL_WDSM_PEER_PAGES 开启，16 KB descriptor；没有接触实际设备或使用真实密钥做组网。 |
| C61 单板实验 probe | PASS（**编译/链接**），166,112 B App | 16 KB descriptor；RV32 objdump 核实六种 8/16/32 位 load/store 均为四字节指令，下一条为 ret；实际寄存器权限与恢复需用户手工 RUN。 |
| 串口日志校验器 | 1 个合成正例 + 4 个合成负例 PASS | 错误计数、几何、重启分割和 SKIP 均拒绝。非实机串口结果。 |

实验固件构建验证了代码可编译，**没有**实测 4 KiB 子页 PMA、实际 cache-off、256 VP 容量、Flash 掉电、远端代码/数据异常并发，也没有实测吞吐或延迟。此前 219/219 完整回归在追加九成员 guarded 用例及暂存写接口前通过；上表以最终 220 项为准。

## 3. 重现主机测试

在仓库根目录，Linux/WSL 中安装 CMake、C11 编译器、OpenSSL 开发头、Python 并激活 v6.1.1 SDK 的 RV32 工具链：

```sh
cmake -S tests/wcp -B /tmp/will-guard-host -DWILL_TEST_NINE=ON -DWCP_SANITIZE=ON -DCMAKE_BUILD_TYPE=Debug
cmake --build /tmp/will-guard-host -j
ulimit -c 0
ctest --test-dir /tmp/will-guard-host -N
ctest --test-dir /tmp/will-guard-host -R '^(wcp9_peer_guarded|wcp_peer_guarded|wcode_footer16)$' -V
ctest --test-dir /tmp/will-guard-host --output-on-failure
```

如果运行环境本身限制 LSan 的 ptrace，可仅以 `ASAN_OPTIONS=detect_leaks=0` 复测并记录；不要把 LSan 关闭后的结果标成泄漏检查已过。针对 `wcp_peer_guarded` / `wcp9_peer_guarded` 应看到 `sum=1047552 native faults=3`、ACK 丢失、隔离恢复、锁和过期引用拒绝。新测试既逐项检查 1024 个数值，也通过子进程真实访问被撤权页应产生 SIGSEGV 来判定权限。主机故障注入中模拟 NOR 的 commit 回调可能在完整写后仍返回错误，必须通过重开校验才重新确定是否持久；不能只依赖返回值。

## 4. 单板门槛（手工 TEST，不自动运行）

**安全前提：** 测试独立工程不初始化 WCP/NVS/Flash 写入，不自动擦除 code/guard。启动仅输出 READY 并等待明确输入 RUN。测试申请单个 16 KiB 对齐 PSRAM 堆块，所有 PMA 操作检查继承的锁和空闲项；仅改变该测试内存。但部署测试 App 本身当然需要用户明确授权写设备。先核对真实板型、设备 ID、8 MiB Flash 大小、现有布局及已有测试固件；全量备份两板、独立 readback 对比并保留。**不直接执行 `idf.py flash`、全片 erase、分区升级或 bootloader 覆盖。** 已有板的 code 分区地址可能与仓库默认不同。

准备完整且确认为 v6.1.1 的 SDK 源树，使用项目脚本在独立路径打三项补丁（如已有独立正确补丁 SDK 则直接 source）：

```sh
tools/prepare-c61-sdk.sh /path/to/esp-idf-v6.1.1 /path/to/esp-idf-will
source /path/to/esp-idf-will/export.sh
idf.py -C tests/transparent -B /tmp/will-c61-probe -D SDKCONFIG=/tmp/will-c61-probe/sdkconfig build
grep -E 'CONFIG_MMU_PAGE_SIZE=|CONFIG_WILL_C61_MMU_16K=|CONFIG_WILL_CODE_FAULT=|CONFIG_WILL_CODE_TRAP=' /tmp/will-c61-probe/sdkconfig
```

预期实际 sdkconfig 为 `CONFIG_MMU_PAGE_SIZE=0x4000`，后三项为 y。记录生成的 ELF/map、分区表与 bootloader 版本。可验证生成 App（不是写板）：

```sh
esptool --chip esp32c61 image-info /tmp/will-c61-probe/willos_transparent_probe.bin
python "$IDF_PATH/components/partition_table/gen_esp32part.py" /tmp/will-c61-probe/partition_table/partition-table.bin
```

若拥有用户明确授权的**实验板**、已经证实既有 bootloader 支持 16 KiB App 以及 WillOS PMA 保留补丁，才作 App-only 部署。例：以板实物已确认工厂 App 起点 `0x10000` 且目标镜像在大小内为前提，用户自行操作：

```sh
# 先确认端口、芯片、实际 Flash 容量；备份命令仅适用于已确认 8 MiB 的板
esptool --chip esp32c61 --port "$PORT" flash-id
esptool --chip esp32c61 --port "$PORT" read-flash 0 0x800000 backup-before.bin
esptool --chip esp32c61 --port "$PORT" read-flash 0 0x800000 backup-verify.bin
cmp backup-before.bin backup-verify.bin
sha256sum backup-before.bin backup-verify.bin
# 读取实际分区表：从备份提取 0x8000 处 0x1000，前提是已核实此板的表位置
dd if=backup-before.bin of=actual-partitions.bin bs=4096 skip=8 count=1
python "$IDF_PATH/components/partition_table/gen_esp32part.py" actual-partitions.bin
# 下列不是通用地址；仅在实际工厂 App 为0x10000且已有 bootloader 兼容、备份已核验时方可执行
esptool --chip esp32c61 --port "$PORT" write-flash 0x10000 /tmp/will-c61-probe/willos_transparent_probe.bin
idf.py -C tests/transparent -B /tmp/will-c61-probe -p "$PORT" monitor
```

串口看到 `WILL_PROBE READY type RUN (no automatic test)`，再输入 **RUN** 回车。保留完整串口输出为 `probe.log`。如果 helper 需要 `will_trap16`，它只读实际表中 subtype 0x41、起点 0x2ec000、大小 0x4000、未加密、已全零的专用保护页；没有则打印 SKIP，不自行初始化、擦除或改表。若检查发现已有设备的 bootloader 不满足，不覆盖；先另作安全部署方案。

```sh
python tests/transparent/check_log.py probe.log
```

预期：`BUDGET mmu=16384 entries=512`、`MAP size=16384 ...`、24 个确定拒绝的子页异常 + 一次共享保护页 illegal-instruction + 一次真实原 store 重试，总计 26；retry 前值 `feedbeef`、目标新值 `12345678`；最后 `WILL_PROBE PASS DATA faults=26 guard=1 before=feedbeef`、`WILL_PROBE PASS COMBINED`。任何 SKIP/FAIL、panic/reboot、不同 C61 地址或计数均不作为通过。日志检查器不连接板、不运行测试。此探针只在单板验证 4 KiB 权限与 fault 机制的前置可行性，**不等价于已经实现/通过真实 WDSM 双板透明读写或正式 WCODE 并发执行**。真实区域预算需同时再运行生产 cluster 下的压力检查，不能直接把探针的空闲虚拟地址当成生产 256 VP 容量。

## 5. 下一阶段

1. 必须先得到上述单板原始串口日志；再复核四个 CSR 项优先级、锁状态、真实 MMU target/PMA cache 属性、IRAM 异常安全和最坏关中断时长。
2. 固定 1 MiB 数据窗证明无堆别名且有安全复制通道后，把 Linux guarded 后备换成真正 C61 后端（不可误用旧 `will_mem_enable_window` 导致 P2P 失效）。先保持 32 VP，实现双板 A→B→A 1024 项、断线/冻结与 worker 取消恢复，并在真实 trap 路径交替测试。补对象跨节点借用/释放栅栏；未决 job 不得复用地址。
3. 仅在 32 VP 上把 Footer 原语接入真实槽分配/扫描/回收，先建立影子缓存：旧有效槽直到新提交、未确认槽隔离、启动复核、全槽固定返回 BUSY。另做等载荷 16 KiB Flash A/B 与磨损预算；不要边改存储边改发布身份。
4. 实际生产布局审计通过才扩大 256 VP，独立验收 VP 索引 0–255 和 wire ID 1–256；再加可信动态清单（分离内容身份/Provider），最后考虑 2 worker 与多版本。仍保持同 numeric VA 版本冲突拒绝，未证明有足够物理区域和安全调度不能解除生产 CMake guard。

性能不提前宣称提升：本轮没有板上 RF/Flash 基准，只有主机状态机正确性和 C61 构建。需要数据路径 P50/P95、无线帧数、真实 owner/CPU 时序；代码路径记录下载、擦除、写入、SHA、Footer、映射和异常恢复的独立阶段，然后确定默认策略。
