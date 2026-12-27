# ESP32-C61 硬件功能自测

自测使用真实 ESP-NOW 后端，在同一套固件上支持 2、4、8 节点。每块板独立输出 PASS 或 FAIL。基准测试模式及 SDK 构建命令见 [WCP 例程总说明](../README.md)。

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
