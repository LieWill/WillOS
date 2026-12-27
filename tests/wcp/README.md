# WillOS WCP 测试例程

本目录集中存放 WCP 的主机故障注入、ESP32-C61 真机例程和串口 CSV 汇总工具。

## WSL 主机测试

依赖 GCC、CMake 和 OpenSSL 开发库。从 WillOS 根目录运行：

```bash
cmake -S tests/wcp -B /tmp/willos-wcp-host -DCMAKE_BUILD_TYPE=Debug
cmake --build /tmp/willos-wcp-host
ctest --test-dir /tmp/willos-wcp-host --output-on-failure
```

默认开启 ASan 和 UBSan。用 `ctest --test-dir /tmp/willos-wcp-host -R wcp_pair -V` 单独运行双节点用例。模拟总线按虚拟时钟推进，所有丢包、重复和延迟都由测试指定。

在 PATH 中提供 riscv32-esp-elf-gcc 可启用 wcode_elf。回归用例覆盖 quorum、term、view_diff、wdsm_parallel、runtime_replay_ready、txn_store、txn_store_fault 和 profile。新增的 `wcp_radio_drain` 模拟共享 MAC 信用与异速切换，验证控制面与持续数据面的进度；`wcp_quorum_view_confirmation` 保留心跳但阻断 VIEW，`wcp_quorum_majority_four` 验证四节点多数派提交；`wcp_txn_store_bootstrap` 验证首份快照损坏及连续 WAL 边界。profile 同时检验旧周期钩子的调度截止时间。runtime 与 wide_runtime 同时校验[遥测快照与串口格式](../../firmware/components/will_telemetry/README.md)。

并发压力可单独执行 `ctest --test-dir /tmp/willos-wcp-host -R 'wcp_(wdsm_pressure|wdsm_runtime_pressure|fetch_pressure|fetch_backpressure|txn_fanout|txn_store_group|gaddr_pressure)$' -V`。

- `wdsm_pressure`：八节点，三个 4 KiB 页迁移与七个节点各三项独立 4 KiB 远端读取同时受理，核验三个事务同时 PREPARING、24 笔操作返回且全部字节正确；`wdsm_runtime_pressure` 通过真实运行时入口与 readiness 调度重复这一场景。
- `fetch_pressure` / `fetch_backpressure`：21 笔读取竞争一个持有者、与 32 KiB 页迁移竞争、P0 全满后重试、过期不写出缓冲，以及两个不同页分配。
- `txn_fanout` / `gaddr_pressure`：八节点并发控制面及两条地址调用在 P0 满载后等待和复核；`txn_store_group` 验证原子组提交、旧 WAL 升级、故障前后恢复与快照轮换。
- 时间输出为虚拟总线模拟时间，并非实际 C61 无线时延。

单信道模型：`ctest --test-dir /tmp/willos-wcp-host -R 'wcp_serial_(single_fetch|single_move|pressure|runtime_pressure)$' -V`。全局固定 6 Mbps，按帧长度计占用，加每帧假定 0.2 ms、按 1 ms 上取整；一次仅一帧在途，节点轮转获信道，关闭碰撞与逻辑时隙。记录业务完成和 ACK 排空、总物理帧、线字节、重传、有效数据、逐消息类型计数。它是理想化模拟，不能替代真机 MAC/射频/Flash 测试。新增 `ack_batch`、`txn_batch`、`txn_batch_fault`、`fetch_batch`、`rpc_rounds` 回归减帧及故障恢复边界。

| 例程 | 预期行为 |
| --- | --- |
| `wcp_star2`、`wcp_star4`、`wcp_star8` | 在全连接网络上运行板级主从自测，所有节点依次看到资源分配、释放和 PASS |
| `wcp_cluster`、`wcp_cluster8` | 2 号为主节点，分别带 2 和 7 个从节点，验证冲突、缺票、撤销、写入失败、分区、重启、旧视图拒绝与快照追赶 |
| `wcp_distributed_alloc`、`wcp_pool256` | 不同节点优先选不同页；256 页满后释放低地址，其他节点能回绕选页 |
| `wcp_direct_fence`、`wcp_direct_batch_gate` | 目标业务票缺失时不发给源复制授权；不同页即使合批也分别受限 |
| `wcp_direct_reorder`、`wcp_direct_vote` | 延迟/重复准备不重复生效；即使已收到 READY 也不可以少票提交 |
| `wcp_codec` | 还原线格式字段；拒绝短帧、错版本和非法字段 |
| `wcp_pair` | 丢两个确认仍只执行一次；离线/重入网拒绝旧报文；全丢明确超时；队列满可检测并可取消 |
| `wcp_four` | 4 节点，worker 之间直连；8192 字节乱序、重复和缺片恢复，P0 先完成 |
| `wcp_mesh` | 8 节点，加密配对逻辑、并发、时钟漂移、资源回收 |
| `wcp_rpc` | 页面读、提交、代码块取回及任务结果；重复请求只调用提供器一次，响应丢失产生业务超时 |
| `wcp_rpc_clock`、`wcp_address_clock`、`wcp_txn_clock` | 首次轮询前或轮询暂停后发起请求，仍有完整的等待时间 |
| `wcp_late_rpc`、`wcp_late_release`、`wcp_late_fetch`、`wcp_timely_fetch` | 区分响应迟到和回调延迟，释放超时后检查实际目录 |
| `wcp_cross_priority`、`wcp_replay_order` | 取消帧丢失后跨优先级发送分片，单帧先发且确认丢失时仍能正确去重 |
| `wcp_page_resize` | 页面重新分配后更改缓冲区大小，验证新范围和旧代次限制 |
| `wcp_security` | 错密钥无法加入，未知源 MAC 和篡改的标签均被拒绝 |
| `wcp_board2`、`wcp_board4`、`wcp_board8` | 在内存链路上运行真机自测状态机，验证所有节点通过 |
| `wcp_board_bad_key` | 验证错密钥使真机自测状态机在入网阶段报告失败 |

托管对象使用 `ctest --test-dir /tmp/willos-wcp-host -R wcp_move_ --output-on-failure`。十三项场景覆盖双批次直传、单片补发、授权或就绪丢失、整页连续迁移与地址复用、主节点作为源和目标、数据丢失、持久化失败、提交消息丢失、并发争用、持有者重启和主节点提交前后重启。旧权证测试单独保留。

## ESP32-C61 例程

主从实验用 [BENCH_CLUSTER 配置和判据](esp32c61/README.md#主从事务自测)。主机运行 `ctest --test-dir /tmp/willos-wcp-host -R 'cluster|star' -V` 可查看同一状态机的模拟耗时。`test_wcp.c` 的 `send_frame` 设定单程延迟 3 ms，`advance` 按 1 ms 推进。`isolated` 指定隔离节点，`drop_src` 和 `drop_forever` 按来源及类型丢帧，`duplicate_type` 制造副本，`fail_write` 模拟持久化失败。首笔正常事务须在 45 ms 首次重传期限前收齐确认。模拟时钟没有计入射频争用和 Flash 写入耗时。

板级配置示例默认进入 `BENCH_SELFTEST`。逐板配置、运行及 PASS/FAIL 判据见 [硬件功能自测](esp32c61/README.md)。下文介绍通用构建步骤和性能基准模式。

在 WSL 加载 SDK 后执行：

```bash
. ~/esp/esp-idf-v6.1.1/export.sh
idf.py -C tests/wcp/esp32c61 build
idf.py -C tests/wcp/esp32c61 -p /dev/ttyACM0 flash monitor
```

1. 无本地配置时，串口只打印 `sta_mac`，可据此收集实际 MAC。复制 `esp32c61/main/wcp_local_profile.h.example` 为同目录下的 `wcp_local_profile.h`。为本次要烧录的节点填自己的 ID、其他节点的 ID/MAC、信道和实验模式。每次修改后为对应设备重新构建、烧录，保留设备 NVS。
2. 进行性能基准时，将两板切换至 `BENCH_WCP`，先用同信道和 128 字节验证回显。扩至 4/8 节点时每个节点配置其余所有设备，启用 `.all_send = true` 可让各节点直接发送。安全实验设置 `.wcp.secure = true`、每个 Peer 的 `.encrypted = true`，填写双方相同、各节点对独立的 LMK 和本地 PMK。密钥配置文件由 Git 忽略。
3. 对照可将两台板都切为 `BENCH_TCP` 或 `BENCH_UDP`，配置相同的 `.ssid`、`.password`、信道及载荷长度。ID 1 开本地 SoftAP 和回显服务，ID 2 连接。UDP 带序号回显确认与有限重试，TCP 复用连接。切回 `BENCH_WCP` 即通过 ESP-NOW 直连。WCP 可分别启用 `.link_only`（不请求 WCP ACK，载荷最多 150 字节）、`.same_priority`、自定义 PHY 速率和统一的时隙参考节点配置。
4. 保持距离、信道、载荷长度、发送周期和持续时间一致。以实际进入发送队列的样本为统计分母，预热后采集数据。重启一个工作节点，检查同网其他设备继续收发，随后观察重入网。实机可在两设备、四设备、八设备和八设备并发四个配置下逐次记录结果。

以监视器日志中的 `sample` 行统计端到端回显，`stats` 行提供 WCP ACK 延迟、发送字节数、重传、MAC 失败和资源峰值。ACK 分位数使用最近 128 个成功样本。计算耗时行的单位为微秒。CPU 行输出任务累计时间与系统累计时间，使用两次采样间的差值计算占用率。

```bash
python3 tests/wcp/summarize.py board.log --seconds 60
```

主固件的 WCP 入口通过 `CONFIG_WILL_WCP_ENABLE` 启用，使用 `firmware/main/wcp_local_profile.h.example` 配置。协议细节见 [WCP 文档](../../docs/wcp/protocol_spec.md)。

全局地址与 WDSM 权证可用 `ctest --test-dir /tmp/willos-wcp-host -R 'addresses|certificate|memory' --output-on-failure` 检查。addresses 模拟同页争用、重复业务 ID、丢票撤销、旧成员视图和非所有者释放。certificate 覆盖共享读、非重叠写、撤销过渡、租约过期与重复提交。

独立硬件探针见 [ESP32-C61 N8R2 硬件探针](port/README.md)。

运行时和远程线程使用 `ctest --test-dir /tmp/willos-wcp-host -R 'runtime|dthread' --output-on-failure`。集群板级入口见 [Runtime 集成例程](esp32c61/README.md#runtime-集成例程)。WCODE 目录、ELF 离线准备和驻留的说明见 [WCODE 例程](wcode/README.md)。

## 本地隔离与映射

Linux 主机运行 `ctest --test-dir /tmp/willos-wcp-host -R 'local_heap|vmem_' --output-on-failure`。四个场景分别验证私有槽、真实访问异常后指令重试、决议中止恢复权限和受控指针访问。详见[分区说明](../../docs/vmem.md)。

## WDSM V2 专项回归

沿用上面的主机构建目录，保持 WCP_SANITIZE=ON。使用 ctest --test-dir /tmp/willos-wcp-host -R '^wcp_v2_' --output-on-failure 运行专项测试，再去掉过滤器运行全套。覆盖发送池、分片缺失、重复数据、损坏数据、快照、排队超时、提交恢复、固定作用域和 256 KiB 迁移。PMA 真实撤权与缺页重试另在 tests/pma 上板验证。
