# WillOS 双 C61 基准套件 v1

用同一次双板运行评估 WCP、Runtime、WDSM 和 WCODE 的串行请求性能。固件、采集器和报告程序都在本目录内。项目直接链接仓库的固件组件，不编译旧探针。对照实验应保持物理板、供电、距离、方向、信道、SDK、编译配置和采样参数一致。交换两板身份时同时交换 MAC 配置和采集端口，各轮使用新目录。

## 准备

使用两块带 8 MiB Flash 和 PSRAM 的专用 ESP32-C61。烧录会覆盖引导区、分区表和应用。运行时写入 NVS 启动代次，节点 1 会修改 0x700000 到 0x7fffff 的 will_code 区域和索引。请先核对并备份需要保留的内容。每次双板启动等待 8 秒供 USB 串口重新连接，再自动开始新一轮，避免无意重复复位。无需擦除整片 Flash。

1. 在 ESP-IDF v6.1.1 环境进入仓库的 benchmarks/c61。复制 main/pair.h.example 为 main/pair.h。分别填写两块板的 STA MAC、随机 16 字节 PMK 和独立 16 字节 LMK，两板共用同一份私有文件。不要提交它、编译产物或 Flash 镜像。
2. 确认两块板的串口与节点号对应。节点 1 为协调者、读取方和代码加载方，节点 2 为初始对象所有者和代码提供方。使用 1470 B 帧预算、固定默认 24 Mbps、WCP v8 认证、加密单播、信用等待，不启用时隙和预擦除。
3. 构建并烧录。下面命令假定 SDK 和串口在同一系统可用。WSL 构建而 Windows 连接串口时，可以在 Windows 用对应构建目录下 flasher_args.json 的偏移和二进制文件执行等价的 esptool 写入。

```sh
export IDF_TARGET=esp32c61
idf.py -B build1 -DBENCH_NODE=1 build
idf.py -B build2 -DBENCH_NODE=2 build
(cd build1 && python -m esptool --chip esp32c61 --port /dev/ttyUSB0 --after no-reset write-flash @flash_args)
(cd build2 && python -m esptool --chip esp32c61 --port /dev/ttyUSB1 --after no-reset write-flash @flash_args)
```

## 采集与汇总

采集器需要 Python 3 和 pyserial，报告程序只需要标准库。关闭串口监视器，从 benchmarks 目录执行以下命令。Windows 可把设备名替换为 COM3 和 COM8。默认不操作复位线。原生 USB Serial/JTAG 推荐示例的 --usb-reset，需要同一 Python 环境安装 esptool 5。它并发调用两次 read-mac 并使用 hard-reset，然后打开串口。若使用普通 UART 转接板，可改用 --reset，在读线程启动后释放 RTS。也可去掉复位参数，手动重启两板后在 8 秒内打开串口。

```sh
python capture.py --port1 /dev/ttyUSB0 --port2 /dev/ttyUSB1 --timeout 180 --usb-reset --out runs/run01
python report.py runs/run01
```

采集目录必须是新目录。capture.json 保存串口和采集状态，node1.log、node2.log 保存原始字节。采集失败保留日志并返回非零值。报告程序检查双端版本和参数、完整起止标记、每一组的样本号、批量大小和两个加载阶段。校验失败时本轮无效，不能把两次运行拼接。建议另存 git rev-parse HEAD、工作树差异和两端 sdkconfig，避免以提交号代替实际构建状态。

| 文件 | 解释 |
| --- | --- |
| profile.json | 两端一致的基准参数和 SDK 版本 |
| samples.csv | 每批墙钟时间 us、每次有效字节 bytes、每批操作数 ops、从零开始的组内序号 i |
| summary.csv | 按节点、场景和大小汇总的单次微秒数、每秒操作和有效 MiB/s |
| stages.csv | 冷加载和重开时逐轮的 Flash、规划、网络和流水线计数 |
| nodes.csv | 各节点全程 WCP、内存和任务栈统计 |
| report.md | 主要延迟分布、冷加载阶段均值、资源数据 |

## 固定口径

| 用例 | 测量边界 | 有效样本 |
| --- | --- | ---: |
| write / read | 节点 2 本地 4096 B 托管对象，每批同一操作 32 次 | 各 100 |
| fetch | 节点 1 发起 4 B、4096 B 只读快照，至回调入口 | 各 100 |
| move | 目标节点发起 acquire 至回调入口，4096 B，按目标节点分组 | 每方向 100 |
| rpc | 节点 1 通过 Runtime 拉取 4 B、4096 B 代码片段，含任务交接，不写 Flash | 各 100 |
| cold | 持久淘汰测试页后调用 acquire_lazy，含规划、无线分发、写入、整页校验、索引提交及 RX 映射 | 5 |
| reopen | 关闭并重新打开加载器，禁用拉取回调，按本地摘要恢复并映射 | 5 |
| hot | 1000 次获取常驻映射、执行 RV32 加一函数、释放 | 5 批 |

前四行每组预热 3 批，预热数据不参与延迟汇总。共 815 条样本。对象按已知模式校验，RPC 逐字校验，代码检查映射物理地址、持久命中和函数结果。热调用校验总和及命中计数。样本缓存在 PSRAM，结束后输出。阶段记录在计时区间之外打印。测量使用同一设备的单调时钟，不跨设备做时间差。

- 延迟为每批 us / ops。分位数使用 nearest rank。批量用例的分位数描述批内平均值，无法表示单次调用的尾延迟。5 组时 P95、P99 都等于最大值。
- 有效吞吐率为总有效字节除以累计测量时间，排除组间空闲。只读重开对应本地恢复，热调用只报告操作速率。该数值不代表无线 PHY 速率。
- samples 中 retry、fast、mac_fail、busy、queue_ms 仅在 fetch 和 move 记录请求端观察窗口的计数差，其他行的零表示未采集。全程计数包括预热、握手和背景流量。fast 和 fragment 可重叠。avoided 只表示反馈时序符合条件的候选次数。
- stages 中 open_us 单列，不计入加载耗时。冷加载不计准备性淘汰。radio_us 是请求从提交到收割的累计时长，wait_us 是调用线程实际花在拉取接口上的时长。写入可能与传输重叠。sectors 记录数据区擦除，internal、external、bounce 以字节计。各阶段不能直接求和。
- min_heap 和 min_psram 是系统记录的最低空闲字节数，largest 是结束时最大连续内部空闲块，stack 和 loader_stack 是任务栈最低余量。节点 2 没有加载任务。
- 本套件使用内存目录和真实 Flash 代码后端。重开未重启设备，显式加载不含硬件取指异常入口。未覆盖事务持久化、并发饱和负载、远程线程、PMA、断电恢复或长时稳定性。

## 失败定位

若 BENCH_END 报错，先检查串口身份与两块板是否同时运行同一版本。-1 至 -6 表示分配、对象访问或内容异常，-7 为运行超期，-8/-9 为任务或网络服务异常，-10 至 -20 为代码后端、安装或执行异常，-22 为 RPC 内容错误，-23 至 -26 为启动资源或 Runtime 初始化异常。底层 API 返回值可能与探针错误号重叠，需结合出现阶段和原始日志判断。
