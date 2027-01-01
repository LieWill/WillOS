# WillOS 开发配置

所有第一方**可配置项**集中从这里查找、维护。ESP-IDF 仍使用标准
Kconfig/menuconfig 和 generated sdkconfig；本目录不是另一套运行时配置解析器。

## 配置入口

| 目录 | 用途 |
|---|---|
| [kconfig/firmware/main/Kconfig.projbuild](kconfig/firmware/main/Kconfig.projbuild) | WCP/集群、Leader、成员位图、页面大小、PSRAM/PMA、C61 透明页池与共同 VA、Quorum、遥测 |
| [kconfig/firmware/components/will_net/Kconfig](kconfig/firmware/components/will_net/Kconfig) | PHY、发送窗口、RX 深度、回调看门狗、信用事件、实验 RTO |
| [kconfig/firmware/components/will_mm/Kconfig](kconfig/firmware/components/will_mm/Kconfig) | 本地私有内存池 |
| [kconfig/firmware/components/will_mmu/Kconfig](kconfig/firmware/components/will_mmu/Kconfig) | PMA 粒度、跨区复制块、Buddy 驻留实验 |
| [kconfig/firmware/components/will_wcode/Kconfig](kconfig/firmware/components/will_wcode/Kconfig) | WCODE 取指缺页、trap、跟踪、Footer 与 metadata-first 扫描、可选 DMA 内存中转 |
| [kconfig/tests/](kconfig/tests/) | 板级实验选项，保持原项目隔离，不混入生产菜单 |
| [profiles/firmware/](profiles/firmware/) | 官方 C61 默认 + 目标补充、普通集群、16 KiB Footer、PSRAM、PMA、Buddy 和回退预设 |
| [profiles/tests/code/](profiles/tests/code/), [profiles/tests/pma/](profiles/tests/pma/), [profiles/tests/wcp/](profiles/tests/wcp/) | 代码/内存/无线板级测试专用预设（包括手动 RUN、旧 PHY A/B） |
| [profiles/tests/transparent_full/](profiles/tests/transparent_full/) / [transparent_pair/](profiles/tests/transparent_pair/) | 256 页/64 槽实测及历史单页双板对照，独立手工 RUN |
| [profiles/benchmarks/c61/](profiles/benchmarks/c61/) | 双板历史 v2 严格固定 24 Mbps 对照预设（非生产默认） |
| [profiles/performance.defaults](profiles/performance.defaults) | 可独立追加的 SDK 编译器性能优化级预设（不改网络/Flash 配置） |
| [profiles/wcode-dma.defaults](profiles/wcode-dma.defaults) | 可追加的 C61 WCODE DMA 实验预设 |
| [profiles/wcp-piggyback.defaults](profiles/wcp-piggyback.defaults) | 可追加的双端协商 WCP ACK/WINDOW 捎带实验（默认关闭） |
| [profiles/wdsm-peer-pages.defaults](profiles/wdsm-peer-pages.defaults) / [9 成员](profiles/wdsm-peer-pages-nine.defaults) | 独立集群的弱 Leader 租约、P2P 页迁移；[布局与兼容性](../docs/peer-page-custody.md) |
| [profiles/wdsm-transparent-pages.defaults](profiles/wdsm-transparent-pages.defaults) | 协调启用 C61 P2P 256 页透明后端、相同 VA 及 layout7 |
| [partitions/](partitions/) | 各项目的公开 Flash 分区布局；默认文件名按各项目路径指向此处 |
| [templates/](templates/) | 节点部署、独立 WCP 测试和 benchmark 的公开配对模板 |
| [project.cmake](project.cmake) | SDKCONFIG_DEFAULTS 兼容路径和构建级 BENCH/WCP 测试选项 |
| `local/`（本地创建，Git 忽略） | 开发者私用配对头及自定义 defaults，禁止提交真实 MAC、密钥、固件和日志 |

Kconfig 定义具有组件/项目作用域：旧 `Kconfig`/`Kconfig.projbuild`
仅保留相对 `rsource` 入口，供 IDF 自动发现。普通生产构建不会意外载入
板级测试项。外部 ESP-IDF 组件的第三方 Kconfig 仍由 SDK 提供，可通过
menuconfig 或本地 defaults 配置。

## 使用方式

从仓库根目录，以 ESP-IDF v6.1.1 为例。默认 WCODE 16 KiB 真实硬件缺页须先在独立 SDK 副本应用 C61、MMU16、trap16 三个补丁；从仓库根目录执行 `tools/prepare-c61-sdk.sh <已有SDK> <新的SDK目录>`，再 source 新 SDK 的 export.sh。

```sh
# 默认 C61 本地固件：16 KiB MMU / shared trap，WCP 默认关闭。
idf.py -C firmware -B /tmp/willos-local -D SDKCONFIG=/tmp/willos-local/sdkconfig build

# 按顺序叠加预设，不改已生成的 sdkconfig。
idf.py -C firmware -B /tmp/willos-cluster -D SDKCONFIG=/tmp/willos-cluster/sdkconfig \
    -D 'SDKCONFIG_DEFAULTS=../config/profiles/firmware/sdkconfig.defaults;../config/profiles/firmware/sdkconfig.cluster' build

# 查看/修改当前构建配置的完整菜单，保存到生成的 SDKCONFIG 路径。
idf.py -C firmware -B /tmp/willos-cluster -D SDKCONFIG=/tmp/willos-cluster/sdkconfig menuconfig
```

`SDKCONFIG_DEFAULTS` 的相对路径从实际项目目录解析。旧命令（例如
`sdkconfig.defaults;sdkconfig.cluster`）仍由项目 CMake 自动映射到中心
公开预设；自定义路径原样保留。目标专用 `.esp32c61` 等后缀的 defaults
保持 ESP-IDF 自动发现语义。启用新的默认值时使用新的生成目录：
现存 `sdkconfig` 的显式值优先于 defaults，不能假设编辑 defaults
会覆盖此前 menuconfig 选择；不要提交生成的 sdkconfig 或 build。
回退按 `sdkconfig.defaults;sdkconfig.mmu16`（16 KiB 显式桩）、
`sdkconfig.defaults;sdkconfig.wcode64trap`（64 KiB 硬件 guard）或
`sdkconfig.defaults;sdkconfig.wcode64`（64 KiB 显式桩）。集群需保留 `sdkconfig.cluster`。
16 KiB 新装默认分区布局含 0x2ec000 的 `will_trap16`、0x400000 的 `will_code16`
和 0x700000 的独立 `will_code_footer`（各缓存 1 MiB）。已有设备的 App-only 更新不改实际
分区表；部署必须备份并核对空区、SDK、实际页尺寸与同批 manifest，勿自动烧录旧设备。

### 16 KiB 后端选择与回退

仅在支持的 C61、16 KiB shared-trap、PSRAM 和 P2P 集群配置下，透明页池自动选用；
`wdsm-transparent-pages.defaults` 可显式协调全组。普通本地/非 P2P 构建不打开透明页池。
Footer 与 lazy 是支持的 16 KiB 配置默认，仍要求有效生产 wrapper 和独立物理分区；
缺区或旧包走受检集中索引。`sdkconfig.footer16` 用于显式从其他 MMU/guard profile
恢复 16 KiB shared-trap 与 Footer，并非需要与默认配置同时重复添加的参数。

需要保持旧 ordinary P2P、集中索引和旧 16 KiB 分区几何时，创建一个本地覆盖文件，
例如 `config/local/legacy-peer.defaults`（不要覆盖已有本地文件）：

```text
CONFIG_WILL_WDSM_PEER_PAGES=y
# CONFIG_WILL_WDSM_TRANSPARENT_PAGES is not set
# CONFIG_WILL_WCODE_FOOTER_CACHE is not set
CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="../config/partitions/firmware/partitions-mmu16-trap.csv"
```

使用新构建目录并将覆盖放在最后（从仓库根执行，仅交叉编译）：

```sh
idf.py -C firmware -B /tmp/willos-legacy-peer -D SDKCONFIG=/tmp/willos-legacy-peer/sdkconfig \
  -D "SDKCONFIG_DEFAULTS=$PWD/config/profiles/firmware/sdkconfig.defaults;$PWD/config/profiles/firmware/sdkconfig.cluster;$PWD/config/local/legacy-peer.defaults" build
```

仅对 Footer 选择 eager 时，不必切换数据后端或分区，只设置
`# CONFIG_WILL_WCODE_FOOTER_LAZY_SCAN is not set`。透明布局7与旧布局6、持久目录、
同 VA 需要全组一致；回退不重解释或自动擦除旧 NVS/缓存。保持原实板分区表并核对
备份，不能将构建命令视作烧录授权。参见[阶段2](../docs/kernel-stage2.md)和[对照实验](../tests/transparent_full/README.md)。

如需自定义公共预设以外的开发设置，可将一个 defaults 文件保存到
`config/local/`，作为列表最后一个参数（建议绝对路径）。不要直接
编辑原项目目录的兼容镜像。修改中心公开配置后运行：

```sh
python config/sync_legacy.py --sync
python config/sync_legacy.py
git diff --check
```

默认命令验证 WillOS Kconfig 定义不重复、旧发现入口指向唯一中心源、
公开 defaults/分区/模板兼容镜像一致、各预设中的 WillOS 配置存在，
且默认分区文件确实位于中心分区目录。同步只复制这些公开表单，
不会查阅、覆盖或输出任何 `config/local/`、私有头、生成配置。

## 私密节点部署与测试配对

复制公开模板到对应 `config/local/` 路径，逐节点填实际地址、信道、
密钥和应用层配置。示例中的地址/密钥仅占位，禁止直接部署。

| 用途 | 模板和本地目标（后缀 .example 删除） |
|---|---|
| 正式节点 | `config/templates/firmware/main/wcp_local_profile.h.example` → `config/local/firmware/main/wcp_local_profile.h` |
| WCP 板级实验 | `config/templates/tests/wcp/esp32c61/main/wcp_local_profile.h.example` → `config/local/tests/wcp/esp32c61/main/wcp_local_profile.h` |
| v2 benchmark | `config/templates/benchmarks/c61/main/pair.h.example` → `config/local/benchmarks/c61/main/pair.h` |

旧组件内私有头仍可使用；同一个项目中中心私有头与旧私有头同时存在
会直接拒绝构建，不会静默选择其中一份。WCODE 实验的 `tests/code/pair.py`
会为指定 PACK 生成独立私密 `pair.h`，保持其原有生成/使用流程，不把真实密钥纳入版本库。

生产 `local_radio.profile`、`custom_rate`、`phy_policy` 与
`local_wcp` 内的运行时控制项（节点ID/成员/加密、MTU、heartbeat、重试、
时隙等）通过模板关联的 C 型别定义填写；运行时 API 明确的非零 profile
仍优先于构建默认。生产默认 PHY 为固定 HT20 MCS7 SGI 72.2/72.2 Mbps
（2.4 GHz，20 MHz），所有对端数量一致，窗口2/4、RX16、MAC看门狗1000ms、
固定速率信用事件开启；实验多片RTO默认关闭。显式 PHY 选择1..6对应
802.11b 1/802.11g 6/24/54/HT40 150/HT20 72.2；旧6/24和固定24/54
使用明确的独立覆盖预设。HT40须两个lane都选5且主信道6。

## 构建级参数与可选实验

- `BENCH_NODE=1|2`、`BENCH_MODE=network|full`：见
  [v2 benchmark](../benchmarks/README.md)。默认 network、两端身份/配置核验、
  同一 nonce、手动 RUN（full 另需明确允许 Flash），不能上电自动测试。
- `WCP_SANITIZE=ON|OFF`：主机 CTest ASan/UBSan 开关，默认 ON。
- WCODE 独立实验的 `PACK`、`WCODE_MODE`、`RADIO`、`OFFLINE_MISS`
  由 [tests/code/build.sh](../tests/code/build.sh) 和调用方选择，并不等同
  ESP-IDF Kconfig；生成 SDKCONFIG/工具链/构建目录也可独立指定。
- `profiles/performance.defaults` 仅显式启用官方 `CONFIG_COMPILER_OPTIMIZATION_PERF=y`，
  默认优化等级不变，独立于 DMA 与网络；编译优化会改变生成的 sdkconfig/hash、
  CPU 时间和可能的代码布局，不能将该模式与旧 -Og 原始 benchmark 直接归因。
- `CONFIG_WILL_WCODE_ASYNC_DMA` 默认关闭，只有支持 PSRAM DMA 的 C61 且选择
  既有 bounce 策略时才使用内存中转。可在实验 defaults 列表末尾追加
  `../config/profiles/wcode-dma.defaults`（firmware 项目相对路径），或通过
  menuconfig 显式开启。PSRAM GDMA 提交后必须等待 RX EOF，再调用正常 Flash 写入 API；
  WillOS 内置分区/NVS 操作共享 Flash gate。已受理的 DMA 超时保留在途 buffer 和 gate
  直到迟到 ISR，其他 gate 操作有界失败。外部应用 OTA、直接 Flash 或不经该门控的 SDK
  后台持久化必须避免并发，否则关闭此实验。该选项不做主 Flash 直接 DMA、不跳过写入校验，
  不承诺写 Flash 与 DMA 并行或已经实板测得收益。
- DMA 启用不强制改变 PSRAM 的普通 malloc 分配策略；若 WCODE 源缓冲实际位于内部 RAM，
  保留原先直接写入路径，不为制造 DMA 计数而增加一次复制。仅对外部 DMA 可达且对齐的
  源、内部 DMA bounce 和满足保守堆余量条件的实际搬运启用；有效中转不超过 1 KiB，另有
  对齐及 GDMA 驱动/描述符开销。需要观察真实传输时，使用配置一致的双 C61 `full` 基准，
  追加 `../../config/profiles/wcode-dma.defaults`（相对于 `benchmarks/c61`），并确认
  两端生成的 `CONFIG_WILL_WCODE_ASYNC_DMA=y`，关注 `dma.csv` 中的完成字节和 CPU 回退，
  不把编译开关等同于实际搬运。该实验要求 FreeRTOS 静态信号量，暂不与独立
  `WILL_PMA_BUDDY` 稀疏 MMU 实验同时启用；应用必须遵守单加载器所有权及对外部
  直接 MMU/cache-state 操作的协调约束。同一设备不得让独立 loader/mapper 并发执行
  `esp_mmu_map_virt`/unmap（包括 `will_port_store_unmap`）与仍在途的 PSRAM DMA。
  其他应用/OTA 的直接 Flash 操作使用公开的
  `will_port_flash_gate_enter/leave`（失败不得继续）；无法协调时保持 DMA 关闭。
- 编译期构造的固定协议线格式、容量上限、算法常量不作为额外用户级配置
  重复定义；需要修改它们时需按相应模块的协议兼容性评估。

历史 852fe8d/V3 基准对照仍可由
`benchmarks/prepare_comparison.py` 准备：它仅复制同一套公开探针和对应中心
benchmark 配置，不把新生产 Kconfig 或私密配置覆盖到旧源码。
严格 AB/BA 比较仍要求双方实际 sdkconfig SHA256 一致；新增选项会改变
生成文件时必须按新的共同兼容配置实验或使用历史版本，不可篡改、忽略或
伪造生成配置的哈希。历史报告保持原口径，不重算为新测试。
