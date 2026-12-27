# ESP32-C61：稀疏 PSRAM 窗口与 PMA 区域合并实验

此为保留的历史独立实验，不是默认生产 WDSM 页池；普通配置已改为 256×4 KiB 和 1 MiB 四软件段后备池，参见[新内存模型](memory-pool.md)。旧 Buddy 实验维护自身 16×64 KiB 布局和原目录格式。不要把不同目录布局的节点混入同一集群。测试使用 ESP-IDF v6.1.1、WillOS 对应的独立实验 SDK 补丁、ESP32-C61HR2 rev 1.0（8 MiB Flash、2 MiB PSRAM）。不是任意 C61 固件、任意 Flash 布局或多核目标的通用保证。

## 工作机制

- 16 个逻辑页，每页 64 KiB，固定窗口从 `0x43c00000` 开始，总计 1 MiB。逻辑编号与物理位置无关；本节点按需向 PSRAM 堆申请对齐物理帧，实际可驻留页数受可用连续堆块限制。
- 目录所有权、物理驻留和当前可访问集合分别维护。逻辑页选择优先紧凑的空闲 Buddy 块和自然对齐的邻居；3 条高优先级 PMA 规则合并**全部等权、连续且自然对齐**的逻辑子区，不能跨空洞。低优先级规则拒绝整个窗口。
- 规则不足时按近期访问重排名，保留正在固定的页，撤销低频区的权限，不迁出其数据。本地驻留页下次访问只需要重建权限；远端页则走原 WDSM 所有权协议。迁出先撤权，再按现有清零流程回收物理帧。
- 不利用无效 MMU 项重试：此前独立探针恢复映射后，并未可靠重试原始读写。此模式为未驻留页映射只读 Flash 占位，并由 PMA 拒绝应用访问。要求 64 KiB MMU 页、8 MiB 以上 Flash，并为实验保留 `[0x600000, 0x700000)` 这一段 Flash 占位范围（不写入该区）。不可将该假设套用到其他自定义布局。
- Buddy 模式使用 CAPS 专用的 PSRAM 堆。先前 WCP 全部队列共用内部 RAM，会导致两板 Wi-Fi 静态 RX 缓冲分配失败。现在仅任务上下文中的普通发送队列、长载荷和重组缓冲位于 PSRAM；Peer 配置和认证密钥留在内部 RAM，Wi-Fi 自有的 DMA 缓冲策略、窗口大小和重试语义未改。PSRAM 不是密钥库。

## 复现

使用仓库根目录、已激活的对应补丁 SDK 工具链，以及不同的新构建目录。不要覆盖已有项目的 sdkconfig。先确认两块测试板的型号、芯片标识和可恢复的 Flash 备份；端口号本身不足以识别设备。

```sh
cmake -S tests/wcp -B /tmp/will-buddy-host -DCMAKE_BUILD_TYPE=Debug
cmake --build /tmp/will-buddy-host -j
ctest --test-dir /tmp/will-buddy-host --output-on-failure

idf.py -C tests/pma -B /tmp/will-buddy-pma -D IDF_TARGET=esp32c61 \
  -D SDKCONFIG=/tmp/will-buddy-pma.config \
  -D 'SDKCONFIG_DEFAULTS=sdkconfig.defaults;../../firmware/sdkconfig.buddy' build

idf.py -C tests/wcp/esp32c61 -B /tmp/will-buddy-radio -D IDF_TARGET=esp32c61 \
  -D SDKCONFIG=/tmp/will-buddy-radio.config \
  -D 'SDKCONFIG_DEFAULTS=sdkconfig.defaults;../../../firmware/sdkconfig.buddy' build
```

- 单板 `tests/pma` 使用一颗真实 CPU，在同板回环上运行两个 WDSM 端点，不等于跨板射频测试。检查日志中的 `buddy split PASS`、`PMA transport PASS`、`buddy DONE`。
- 双板使用[WCP 板级例程](../tests/wcp/esp32c61/README.md)的私有配对头，为各板分别编译镜像：`BENCH_RUNTIME`，节点 1/2（协调者 1），roster `0x03`、同信道、对端 STA MAC、匹配的加密配置。不要提交本地配对头、已配对固件、Flash 备份或原始私有日志。`sdkconfig.defaults.psram` 是普通 Runtime malloc/PSRAM 对照，不与专用 Buddy 配置混用。
- 核实两板生成的 `CONFIG_WILL_PMA_BUDDY=y`，Bootloader 缓存中 `WILL_PMA_LAYOUT=ON`。没有配对头的构建不会自动加入无线网络。先保留两板串口日志，再同步复位。
- 节点 2 分配 8192 B 并按已知模式填充，节点 1 通过只读快照确认末字节就绪后才启动首次原生加载。成功必须同时看到逐字节不匹配数为零、访问缺页计数增加、节点 1 PASS，以及原所有者节点 2 的 `ownership_moved`。单方日志或单次无线发送成功不足以证明迁移。

## 2026-12-27 实测

| 场景 | 结果 | 解释 |
|---|---|---|
| 主机全量 | 111/111，包括 RV32 ELF 和 Buddy | 新用例穷举 16 页的 65,535 种非空集合，检查合并、拆分、固定页与不越权覆盖。 |
| 单板 PMA/WDSM | 离散物理帧、相邻逻辑页合并、拆分和回收通过 | 4 个离散驻留页轮换的指定 32 次访问：16 次命中、16 次本地权限缺页，缺页平均 9,971 µs。不是稳态性能分布。 |
| 单板容量口径 | 驻留掩码 `0x55`，即 4×64 KiB=256 KiB | 该阶段 4 个 8 KiB 载荷共 32 KiB，载荷占所分配页内存 12.5%；并非全板 PSRAM 利用率或物理上限。 |
| 两块真实 C61，信道 6，加密 ESP-NOW | 8192 B 全部相符，所有权 2 → 1，双端 PASS | 一次样本：从首次加载开始至该读返回 143,867 µs；包括全量逐字节校验共 144,658 µs；接收端工作任务共 146,931 µs。不代表 P95/P99。 |

以上无线结果是实验例程与实验 SDK 的两板结果，不是生产固件全功能认证。未覆盖 4/8 节点、掉电恢复、长期压力、无线干扰分布或所有硬件步进。复用时应重新评估可用堆、CPU 临界区和保护窗口布局。
