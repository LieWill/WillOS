# WillOS 双 C61 基准套件 v2

本套件以**同一探针、相同 API 与同一测量口径**比较 WCP、Runtime、WDSM 和 WCODE。WCP 线协议仍是 v8。默认 `network` 模式只做 RAM/无线业务，另选 `full` 才测代码 Flash 冷加载与持久命中。

## 安全启动与配置

- 使用两块专用 ESP32-C61HR2（8 MiB Flash、2 MiB PSRAM），ESP-IDF v6.1.1；保留原 SDK commit、补丁、编译优化、物理板位、距离、方向、供电和信道。**不要在普通业务板或者尚未确认的旧 v1 固件上调用复位/烧录命令**：旧 v1 上电会自动跑测试。
- v2 复位/上电仅输出 `BENCH_READY`，每秒重报，不初始化网络、不预约 NVS epoch、不执行测试。采集端验证两个不同角色的固件与统一构建参数后，明确授权才向两板发送同一 `RUN <32位十六进制nonce>`。每次启动只接受一个有效命令；不会自动重跑。使用 C61 原生 USB Serial/JTAG **主控制台**作为输入，副控制台只能输出不能接收 RUN。
- 两模式开始后会写入一次 NVS WCP 启动代次；`full` 另在节点1的 0x700000–0x7fffff 代码分区安装/淘汰测试页及持久索引。默认 `network` 不做代码 Flash 数据区擦写，也不做后台预擦。full 的真实C61可执行地址映射须按[代码分页文档](../docs/code-paging.md)准备同一专用 SDK 补丁版及匹配 bootloader；用未修改的官方SDK交叉编译通过不等于映射已实测通过。先核对并备份需保留的分区、数据和固件；无需擦除整片 Flash。
- 本 v2 历史可比探针显式固定 PHY **24 Mbps**（不是24 MHz信道宽度，不代表当前生产默认HT20 72.2 Mbps，见 [新PHY选型实测](../docs/benchmarks/c61-20261229/README.md)）、P0/数据共享在途计数的2/4上限、RX16、MAC callback watchdog1000ms、credit event开启，多片实验RTO、反馈额外插队、控制保护和时隙关闭。探针先用与生产相同的配置解析和信用策略函数检查这些设置，再显式传入固定 profile；不接受残留的 split/custom/legacy credit/multi-RTO 配置。两端在实际 Runtime ACTIVE 后核对真实协商的1470 B、single1442、stride1438、8192 B消息、compact、secure、owner优先级5。
- 节点1是协调者、读取方和加载方；节点2是初始对象所有者/提供方。应用和双方构建身份由固件本身输出，不把请求帧长视作协商帧长。节点2将本轮 nonce 写入单独的普通 WDSM 标记页，节点1从远端读取并验证成功后才开始远程测量/代码加载，防止错轮误运行。禁止泄露配对资料。

## 构建（两角色独立生成 sdkconfig）

从仓库根目录复制 `config/templates/benchmarks/c61/main/pair.h.example` 到 `config/local/benchmarks/c61/main/pair.h`（先创建目录，旧的 `benchmarks/c61/main/pair.h` 仍兼容，但不能同时存在两份），填写两块板的 STA MAC，随机16字节 PMK/独立16字节 LMK；两角色使用同一份私有文件。不要提交此文件、编译产物或 Flash 镜像。探针构建预设统一位于 [config/profiles/benchmarks/c61](../config/profiles/benchmarks/c61)，旧路径仍兼容。以下在可用 ESP-IDF v6.1.1 环境执行。

```sh
cd benchmarks/c61
export IDF_TARGET=esp32c61
idf.py -B build1 -DSDKCONFIG="$PWD/build1/sdkconfig" -DBENCH_NODE=1 -DBENCH_MODE=network build
idf.py -B build2 -DSDKCONFIG="$PWD/build2/sdkconfig" -DBENCH_NODE=2 -DBENCH_MODE=network build
```

若使用旧 build 或 sdkconfig，先用新的构建目录和 sdkconfig；运行期会拒绝不兼容配置。两角色 `BENCH_READY` 共同字段包括实际源码 HEAD、固件树内容哈希、探针内容哈希、SDK commit/未提交补丁及子模块状态哈希、最终 sdkconfig SHA256；另有各应用实际 ELF SHA256。编译后的角色应用必须不同。记录同一批构建产物，不在配对测量间重新构建/改变参数。SDK工作树补丁须保持一致；相同版本字符串不足以证明 SDK 一致。

**只有完成设备身份核对并获准烧录时**，按 `build*/flasher_args.json` 或 `idf.py -B build1 -p <节点1串口> flash` / `build2` 对应操作。两端镜像不能简单互换：交换物理角色时同时修改配对MAC并生成对应两份角色镜像。首次烧录会覆盖 bootloader、分区表和应用；同分区方案中后续可依据官方 Flash 参数使用 app-only 更新。Linux 构建/Windows 串口连接时可从对应构建目录复制镜像与 Flash 参数，勿混用构建目录。

## 采集与校验报告

Python3，采集器需 pyserial（USB reset 另需 esptool 5）；报告只需标准库。先确认两板运行 v2 且已经上电，关闭其他串口监视器。从 `benchmarks` 目录运行：

```sh
python capture.py --port1 /dev/ttyUSB0 --port2 /dev/ttyUSB1 \
  --physical1 A --physical2 B --expect-source "$(git rev-parse HEAD)" \
  --mode network --run --timeout 180 --out runs/run01
python report.py runs/run01
```

Windows 可用 COM3/COM8 等实际设备名。默认不主动复位；已确认 v2 后才可为下一轮使用 `--usb-reset`（原生USB Serial/JTAG）或 `--reset`（普通UART复位线）。`--run` 是手动武装授权；两个 READY 不齐、角色/构建/模式不符，不发送 RUN。若确需冷加载，构建两角色 `-DBENCH_MODE=full`，采集改为 `--mode full --allow-flash --run`。两模式都不会在随后的上电自动跑。每轮使用新目录；失败保留原始日志，不补样，不将两轮拼接。

报告要求 capture.json、双端原始日志SHA256、相同 nonce、版本/参数/构建身份、完整 start/link/total/end 和样本 coverage 一致。实际 driver callback 统计必须全部可核验为24 Mbps，`cb_rate24 == tx`（两端已排空在途、无其它/未知速率、无PHY切换及排空等待），否则该轮不能作为固定24的严格性能证据。回调速率仅证明 SDK 回调元数据，非对每个 RF 自动重传、PHY ACK 或 airtime 的独立抓包证明。报告不要求跨板帧严格相等（两端采样截止和无线接收不同），也不把自动重传或 WCP retry 当作射频丢包率。

## 统一测量口径

| 用例 | 测量边界 | 每组有效样本 |
| --- | --- | ---: |
| write / read | 节点2本地4096 B托管对象，每批同一操作32次；分批让网络 owner 返回服务 | 各100 |
| fetch | 节点1的4 B、4096 B只读快照，从调用前到完成回调入口 | 各200 |
| move | 目标节点发起 acquire 至回调入口，4096 B，按目标分组 | 每方向100 |
| rpc | 节点1通过Runtime拉取4 B、4096 B代码片段，含任务交接、不写 Flash | 各200 |
| cold（仅full） | 持久单页淘汰后，从共同 acquire_page_async 入口到映射就绪；固定协商批次8184 B、9次RPC、异步流水线、4 KiB write quantum + 1 KiB bounce，关闭预擦 | 5 |
| reopen（仅full） | 关闭并重开加载器，离线 acquire_page_async，本地摘要验证与映射 | 5 |
| hot（仅full） | 1000次共同 acquire_page(已映射) + RV32加一函数 + release | 5批 |

前四行每组3次预热，不参与样本汇总。network共1200条，full共1215条。阶段顺序固定为本地读写、nonce握手、远程fetch、双向迁移、RPC、（可选）冷/重开/热。采集记录在PSRAM/固定小缓冲中，完成后统一输出；测时使用同一设备的单调时钟，不跨设备相减。对象数据、RPC内容、代码映射物理地址、持久恢复、SHA及函数执行结果均校验。旧的新规划器与新版 `acquire_lazy` 不混入共同路径，以免将API更换/探针开销与调度变化混为一谈。生产集群仍有独立真实截止调度、NVS事务和更多工作负载；本套件采用一致的兼容 step 及RAM目录，不代表完整生产集群容量。

| 文件 | 含义 |
| --- | --- |
| capture.json / node1.log / node2.log | 双端构建身份、nonce、A/B物理对应、采集元数据、原始字节及摘要（可能包含本地设备路径，勿公开未经脱敏的日志） |
| profile.json | 共同构建/配置/协商及两端 app SHA、物理角色、nonce |
| samples.csv / summary.csv | 每批墙钟us、有效字节、操作数、均值及 nearest-rank 分位 |
| stages.csv | full阶段记录；network仅标题 |
| dma.csv | 支持该统计的固件逐次冷加载 DMA/CPU bounce 数据；无记录表示未采集（例如历史固件或 network），不是成功执行零次 |
| nodes.csv | 两端回调速率、PHY变化、资源与协议统计 |
| report.md | 单轮摘要 |

- 读写和热调用分位是批内每次平均，不表示单次尾延迟；5组时P95/P99等于最大值。有效吞吐率排除组间空闲，并非无线PHY速率。
- `retry/fast/mac_fail/busy/queue_ms` 仅在fetch/move的请求端操作窗口记录；其余组零表示未采集，非实测无重试。队列等待是累计软件首次发送前等待（并非从墙钟直接扣减的单一阶段），`busy` 是远端零接收窗口事件。
- `feedback_matched` 为同ticket/分片的关联事件，`feedback_late = feedback_late_ack + feedback_late_window` 只计严格本机 enqueue < retry-decision < dispatch。避免重试为候选，非实际空口节省。历史852没有credit等待时长及额外RX避免计数，输出 `credit_timing=0/avoid_tracking=0` 与零占位；不得解读为实测零。
- 可选 `CONFIG_WILL_WCODE_ASYNC_DMA` 默认关闭。启用后仅对符合条件的内存→内部 bounce 搬运提交 GDMA，并在普通 Flash API 前等待完成；没有宣称 Flash 写入本身用 DMA 或与 PSRAM DMA 并行。`dma.csv` 的 `configured` 是编译配置，`eligible/submitted/completed/bytes/fallback_bytes` 记录实际处理路径，`setup_failures/submit_failures/timeouts/wait_us` 区分建链、提交和等待；启用不等于每字节实际由 DMA 搬运。用于评估同条件下的 cold 实测，不改变跑测武装要求。
- 冷加载不含准备性淘汰、open及批次查询；阶段可能交叠，不能直接求和。Flash擦除和写入受初始槽状态影响，须单独记录，不能用未配对旧结果作因果归因。映射热命中不再读性能时钟；只给slow-path记录lookup/fault分项。历史852不提供lookup/plan分项，零表示缺该项。
- 无并发饱和、多物理节点、事务持久化、断电恢复、硬件异常入口或长时压力结论。

## 上一个正式版与 V3 的同套探针对照

旧 v1 [run3](../docs/benchmarks/c61-20261228/v3-run3/README.md) 的815条及更早的数据是历史观测，缺少 v2 必需的身份、速率、协商数据，不能升级为 v2 或作为父提交的直接A/B。

从本版本仓库创建隔离的历史工作树，复制**相同公开探针**，不改历史 firmware 目录、不复制密钥：

```sh
python benchmarks/prepare_comparison.py ../willos-bench-852
# 可选未修复的原始 V3：
python benchmarks/prepare_comparison.py ../willos-bench-v3 \
  --revision c9491b01b392d0fb6395032ada2b8e35c0aea447
```

按上文在每个工作树复制相同角色的私有 pair.h、独立构建与采集；适配器仅对852缺失的统计字段标注不可用。基准优先 network 模式。固定物理角色同一组先 A=852 与 B=最新版本交替运行 AB、BA（可再加重复配对），每组保存原始数据，并对交换角色另做 AB/BA；相同安排内不得改镜像身份。完整 cold 另开少量成对 full 试验，匹配 Flash 初态/磨损，避免重复擦写。

```sh
python benchmarks/compare.py \
  --baseline 852fe8d1eccb7e1e41c5578526c2d34e20a17b12 \
  --candidate "$(git rev-parse HEAD)" \
  --pair runs/A1 runs/B1 --pair runs/B2 runs/A2 --out runs/ABBA
```

compare 会从原始日志重新校验，要求每个物理安排含AB和BA、时间递增、不同nonce、匹配SDK/config/suite/link及稳定的同角色镜像，输出逐对 mean/P50/P95/P99/max/吞吐变化和配对变化范围。若 real-board 结果仍回退，再分离信用门控、FIFO/信号量唤醒及超时扫描，保持24 Mbps与窗口，不盲目扩窗/回滚。本次代码修复未冒充任何新的双板实测。

## 宿主检查

```sh
python benchmarks/test_benchmark.py
python benchmarks/test_comparison.py
cc -std=c11 -Wall -Wextra -Werror benchmarks/test_run_command.c -o /tmp/will-run-test && /tmp/will-run-test
```

两个Python测试套件均使用明确标识的合成夹具，检查正确采集/报告、错误配置/nonce/速率/协商/统计/配对的拒绝，不作为硬件性能数据。
