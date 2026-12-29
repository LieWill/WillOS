# ESP32-C61 硬件功能自测

自测使用真实 ESP-NOW 后端，在同一套固件上支持 2、4、8 节点。每块板独立输出 PASS 或 FAIL。基准测试模式及 SDK 构建命令见 [WCP 例程总说明](../README.md)。

普通自测的PHY随正式系统使用固定 HT20 72.2/72.2 Mbps（20 MHz）默认；实验入口不自动继承正式集群的信用事件开启策略，便于历史负载复现，可显式配置测试credit策略。历史PHY/WCP独立A/B使用 `sdkconfig.defaults;sdkconfig.wcp-phy` 或 `sdkconfig.defaults;sdkconfig.wcp-policy`，这两份专用配置明确启用旧6/24 profile、2/4 credit及手动RUN；探针启动时核验基线且在不符时退出，不把新生产默认误作旧基线。请用新的SDKCONFIG或检查显式兼容选项，勿对未授权/含业务数据的板直接运行基准。

## 主从事务自测

第一次启动时记录每块板的 `sta_mac`。在 `main/wcp_local_profile.h` 写入各板配置。下例用于一主一从，先把占位 MAC 替换为对端的 STA MAC，再把 `LOCAL_PMK` 和 `PAIR_1_2` 定义为本地 16 字节数组初始化列表。各板使用统一 PMK，每条主从链路两端使用相同且独立的 LMK。两种密钥都要填入实际值。将 `MY_ID` 定义为本板的 1 或 2。

```c
static const bench_profile_t local_bench = {
    .mode = BENCH_CLUSTER, .master = 1, .roster = 0x03,
    .radio = {.channel = 6, .pmk = LOCAL_PMK},
    .wcp = {
        .local_id = MY_ID, .secure = true, .frame_limit = 250,
        .peer_count = 1,
        .peers = {{.id = 3 - MY_ID, .encrypted = true, .lmk = PAIR_1_2,
                   .mac = {0x02, 0, 0, 0, 0, 3 - MY_ID}}},
    },
};
```

- 扩至连续 ID 的 4 或 8 块板时，全部设备将 `roster` 改为 `0x0f` 或 `0xff`。每块板为其余每台设备配一项加密 Peer，`peer_count` 分别为 3 或 7。每对设备独立配置一把两端一致的 LMK。也可使用其他主节点 ID，所有板的 `master` 和 `roster` 必须一致。
- 在项目根目录加载 ESP-IDF 环境，逐板运行 `idf.py -C tests/wcp/esp32c61 -p /dev/ttyACM0 flash monitor`，按实际串口替换端口。让全组在 90 秒内完成自测。主节点将资源 0 分给 ID 最小的从节点，再释放，单次准备超时 3 秒。
- `cluster,applied,节点,代次,所有者,耗时毫秒` 应依次出现代次 1 和 2。第二次所有者为 0。编号最小的从节点通过全局地址接口申请页面 0，再释放该页。发起节点记录从提交请求到本地目录应用决议的耗时，其余节点填 0。每个 ID 均打印 `cluster,result,节点,PASS` 才算通过。配置不符、超时、事务撤销或资源内容不符会产生 FAIL。
- 此例使用内存目录，每轮一起重启所有板。WillOS 主固件的 NVS 配置和故障恢复规则见 [协议说明](../../../docs/wcp/protocol_spec.md#单主节点与事务)。

## 全互联自测配置和烧录

1. 准备 2、4 或 8 块 ESP32-C61 和对应的 USB 数据线。ESP-NOW 直连只需要为各板供电并打开串口监视器。
2. 用无本地配置的固件启动各板，记录串口打印的 `sta_mac`。复制 `main/wcp_local_profile.h.example` 为 `main/wcp_local_profile.h`。每块板填入唯一节点 ID、其余所有板的真实 STA MAC 和统一信道，设置 `.mode = BENCH_SELFTEST`。
3. 为每块板切换到对应配置后构建和烧录。最后让所有板在约 30 秒内启动，并分别保存串口日志。先关闭时隙做基础测试，再使用相同节点表启用时隙复跑。
4. 测试安全模式时，所有板启用 `.wcp.secure`，使用配置的 PMK，给每一对节点独立分配相同的双向 LMK，并把对应 Peer 标记为 `.encrypted = true`。8 节点测试要求每块板配置另外 7 个加密 Peer。

## 自动验证项

- 无节点配置时（不启动无线）和 BENCH_SELFTEST 入网前，使用与正式 WCP 相同的 ESP-IDF 加密封装验证 SHA-256 与 HMAC-SHA-256 的标准已知答案。日志必须为 `selftest,crypto,PASS`；若为 FAIL 则停止，不跳过认证继续运行。此项需要实板执行，交叉编译本身不代表验证通过。
- 全部预期节点加入，对每个对端直接单播并校验 48 字节回显。每条对端路径的首个 WCP ACK 由测试代码故意丢弃，重发走无线链路，接收处理器执行一次。
- 向环中下一节点发送无处理器的可靠状态消息，验证收到 NACK。
- 以节点 ID 错开大报文，向环中下一节点传输并回显 8192 字节，逐字节校验分片重组结果，并检查重组槽回收。
- 检查实际驱动报告过 MAC 发送成功。只有所有预期 ID 都输出 `selftest,result,<ID>,PASS`，该轮才算通过。可等待约两分钟收齐结果。 `FAIL` 行包含原因、阶段和对端，阶段 0–4 依次表示加入、短包、NACK、大包、结果汇总。

## 断电重入网和错误密钥

- 自动自测完成后保持各板运行。任选一个工作节点断电至少 4 秒再启动。其他板的 `selftest,peer` 行应依次显示该节点离线、以更高启动代次重新上线。可同时观察其他节点的在线状态。此步骤关注状态转换，重新启动的板会开始新一轮自测。需要再次收齐全部 PASS 时，清空旧串口日志并同时重启全组节点。
- 单独进行双节点加密负例。把一侧的 LMK 改为不匹配值，烧录后从两板同时启动。预期均在加入阶段输出 `FAIL,deadline,phase=0`。恢复成匹配密钥并重新启动后，确认两板均自动报告 PASS。

## Runtime 集成例程

沿用主从自测的 2、4 或 8 节点配置，将所有板的 `.mode` 设为 `BENCH_RUNTIME`。编号最小的从节点分配 513 字节对象。主节点取得所有权并修改 4 字节，然后拉取资源快照、重复创建同一线程、查询并回收。工作节点在任务执行后主动重新获取对象，逐字节验证数据并释放。其他节点检查释放后的目录。这里第二次迁移是工作节点为验证数据主动发起的访问。

每次从冷启动开始采集各板串口。预期输出 `runtime,worker_snapshot`、`runtime,thread_result`（结果 84）、`runtime,wdsm_migration,verified`，各节点输出 `runtime,result,节点,PASS,阶段,原因,耗时毫秒`。若部分板失败，保留对应阶段和完整日志。例程使用内存事务持久层和内置线程函数，适合通信与实际 FreeRTOS 执行验证。Flash 取指和异常记录使用独立硬件探针。

性能数据请同时保留板型号、IDF 版本、Wi-Fi 信道、节点数量、负载、样本数、RTT P95/P99、吞吐、CPU 占用、RAM/PSRAM 和恢复耗时。WCP 模式可继续产生既有性能 CSV。Runtime 样本的耗时用于比较同一测试配置下的端到端结果。

### ESP32-C61HR2 双板 Runtime 内存配置

在两块带 2 MiB PSRAM 的 C61HR2 v1.0 上，默认配置运行加密 `BENCH_RUNTIME` 时，Wi-Fi 初始化报告 `Expected to init 10 rx buffer, actual is 1`。已按上文设置各板独立的安全配置后，可从仓库根目录为每块板分别构建。更换节点时请切换本地配置并使用独立的构建目录。

```bash
cd tests/wcp/esp32c61
build="$HOME/will-runtime-psram-node1"
idf.py -B "$build" -DSDKCONFIG="$build/sdkconfig" \
  -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.psram" build
```

使用新的 sdkconfig，避免已有配置覆盖 defaults。该选项允许较大的 malloc 分配优先使用 PSRAM，并为 DMA 等内部请求预留 32 KiB。启动日志应出现 `Found 2MB PSRAM device` 和 `Reserving pool of 32K`。两板均须输出 Runtime PASS，并核对线程结果 84 和迁移校验行。无 PSRAM 的板请勿使用此配置。C61 v1.0 启动日志提示外部 RAM 内容不受 Flash 加密保护，本配置仅用于测试，使用独立测试密钥。

### 可选：双 C61 稀疏 Buddy 实验

仅当 `CONFIG_WILL_PMA_BUDDY=y` 时，`BENCH_RUNTIME` 使用专用双板探针，普通 Runtime 例程保持不变。构建步骤、验收条件、实测延迟与限制见 [C61 Buddy 实验](../../../docs/c61-buddy-lab.md)。

### 双 C61 普通内存池专项（WCP v8）

仅用于两块带 2 MiB PSRAM 的 C61。按上面的加密配置设置 BENCH_RUNTIME、master=1、
roster=3、frame_limit=1470，节点 ID 为 1 和 2。使用普通 ESP-IDF v6.1.1，
不启用 PMA。每次切换本地配置都使用独立构建目录。在本目录执行下列命令。

```sh
build="$HOME/will-pool256-node1"
idf.py -B "$build" -DSDKCONFIG="$build/sdkconfig" \
  -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.pool256" build
```

确认生成的 sdkconfig 含 CONFIG_WILL_TEST_POOL256=y。两板使用内存目录，
一起启动，保留双方串口输出。探针只在该选项启用时替换普通 Runtime 例程。

1. 节点 2 首配第 32 页，节点 1 从页 0 开始填满其余 255 页。每页写入 4096 B
   独立模式。节点 1 扫描本地页，逐字节校验并确认第 257 次分配返回 NO_SPACE。
2. 预期 scan 行 allocated=255、resident=64、dirty=255、hits=239、
   misses=16、replacements=16。计数仅包含扫描阶段的本地段访问。
3. 节点 1 释放页 0 作为就绪标记。节点 2 取得页 255，核对数据和原有页 32，
   对页 255 逐字节取反，再释放页 32。节点 1 重新取得页 255，核对全部修改并释放。
   acquired 行计时从提交取得请求到本地完成回调，包括通信和事务等待。
4. 90 秒内两端都应输出 pool256,result,<ID>,PASS。两端同时检查旧引用不可读。
   失败时保留 phase、index、reason 以及启动日志。最低空闲堆、结束时最大连续空闲块和任务栈余量单位为字节，不代表同一时刻。

本例覆盖主节点分别充当源、目标的两种迁移，未覆盖独立第三方协调者、
目标投票丢失或掉电恢复。四个驻留段由软件管理。

### 双板性能测试（WCP v8）

使用独立测试板，沿用上节的双板加密 BENCH_RUNTIME 配置。
**测试会修改分区表并擦写专用代码区**。先备份每板的 [0,0x120000) 和
[0x700000,0x800000)，核对分区及设备标识，结束后恢复并回读校验。
用新的构建目录和 sdkconfig，将 defaults 改为
`sdkconfig.defaults;sdkconfig.perf`，确认 CONFIG_WILL_TEST_PERF、
CONFIG_SPIRAM_USE_MALLOC 和自定义 perf.csv 生效。使用对应的引导、分区表和应用。
两端均须出现 perf,result,<ID>,PASS。

- 节点 2 在同一页执行 32 次 4 KiB 写及 32 次读，输出每批总耗时。
- 节点 1 对该页各取 200 次 4 B 和 4096 B 快照，双方交替取得所有权共 200 次（每方向100次）。
  耗时从调用前至回调进入，结果校验与打印在计时外。探针记录事务阶段的本机单调时钟，入网失败时输出诊断，不跨节点时钟直接相减。
- 节点 1 显式请求一个 64 KiB RV32 测试页，含加一函数和 NOP 填充。独立加载任务
  通过 WCP 按协商批次拉取（1470 B 帧上限下8184 B/批，64 KiB共9批），使用 WCODE 的真实 Flash 后端、摘要校验及固定地址 RX 映射，分列拉取、擦除、写入、校验、索引提交和映射。
  清空测试索引的时间不计入冷加载。重开加载器时不提供下载函数，随后测量
  1000 次获取映射、调用、释放的总时间。共5组冷/重开/热测量，均执行结果校验；未测硬件取指异常或断电启动。
- 执行 `python3 perf_compare.py --run normal board-A.log board-B.log --run swapped board-A-swapped.log board-B-swapped.log > perf.csv` 汇总；交换角色时重新配置两板，保持A/B文件的物理板顺序不变，记录任何未入网/失败运行。
  P95 用最近秩，小样本时等于最大值。吞吐仅计业务载荷除以各操作累计耗时。
  原日志另含代码分阶段计时、WCP 帧及重试计数、堆最低水位。两板计数从各自
  首次服务到各自完成，含同步和结束信号，不能视为单次请求的精确帧数。

最新实机性能报告：[WCP v8 双 C61 同口径对比](../../../docs/benchmarks/c61-20261228/performance-v8.md)。

### 固定24 Mbps ACK/RTO/窗口可靠性对照

`sdkconfig.wcp-reliability` 是与历史PHY A/B不同的 RAM-only 专用探针：所有阶段在首次peer配置与实际提交上均固定24 Mbps（沿用显式6/24 profile仅供速率分类），默认2/4信用额度。独立比较 feedback grace 20 ms、lane preflight、coalesced wake；两配对、每个阶段334次P0 RPC，同时测干净负载和真实WCP 4KiB RAM/64KiB WCODE manifest + SHA校验混合负载。每候选独立开关，候选和基线顺序交错；该轮等量基线不使用后续正式信用事件策略。

使用两块已准备且身份已验证的专用C61HR2测试设备，各自独立构建目录与私有profile，不将配对资料提交。构建命令：
```sh
idf.py -B "$HOME/will-wcp-reliability-node1" \
  -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.wcp-reliability" build
```
核验本轮完整Flash备份和App分区边界；如已有匹配引导与分区，只写应用区，不需重写引导/分区、WCODE缓存或业务数据。必须等两板安全await_run后手动RUN；两端须报告24阶段（关闭可选wake时16阶段）和PASS，保存原始串口记录在本地。真实板角色交叉使用另外一份经身份核验的新App配置。解析：
```sh
python3 perf_wcp_policy_compare.py role1.log role2.log --operations operations.csv > summary.csv
```
不把MAC成功/回调速率统计等同于真实无线无丢包；全片已发未收到终态ACK只是候选原因。实际发送信用拒绝等同软件阻塞，不代表SDK BUSY。以上均为同口径对照，非完整WDSM所有权迁移、Flash冷加载或八节点弱链路验收。


### 固定24 Mbps 自适应反馈 A/B

`sdkconfig.wcp-adaptive-feedback` 独立比较multi RTO、反馈优先、信用等待、三项组合（可关闭combo）。当前生产默认固定HT20 72.2、信用事件开启；此独立A/B的基线强制从旧信用等待和旧RTO开始，候选按相位启停（不继承生产默认）。试验沿用显式6/24用于分类、初始peer与所有实发固定24、原2/4窗。每候选/负载2对×250 P0，并行RAM 4KiB和64KiB摘要校验。每相位先等量、未计时的4KiB/64KiB热身，通过双边排空再ARM计时，估计器自然保留本会话学习（并非每相位冷估计）。输出分class训练/当前估计和严格已认证局部反馈时间关系，未测弱链路、8物理板或Flash路径。

用户指定两块真实测试设备：四种物理板×角色分别建独立profile/编译目录，不能把原本面向某块物理板的两个普通角色App直接互换（对端将等于自身）。核验fresh本机MAC、目标角色/对端MAC、实际编译角色对象执行、最终ELF code/App摘要、完整8MiB备份、已匹配的真实分区，才做App-only写入；四份镜像均须提前验证且不同。仅测试App，勿刷启动器/分区、全片擦除、eFuse、业务数据和WCODE区。手动RUN前等待双方ready。结束后须捕获双方 `result` 与独立唯一 `export_done`，不要仅凭首个PASS停止串口，缺失原数据保持验证失败。解析器对旧日志仍兼容，统计输出完整验证状态。
