# WillOS

**面向资源受限嵌入式设备的轻量级分布式计算与控制系统**

WillOS 基于 ESP-IDF / FreeRTOS，为 ESP32-C61（目标模组 N8R2）提供统一的全局逻辑地址、可迁移所有权的分布式共享内存（WDSM）、代码目录和远程线程服务。节点通过自定义的 **WillOS Communication Protocol (WCP v8)** 在 ESP-NOW 上直接通信，不依赖 IP 路由器。

当前集群采用配置指定的单领导者协调、节点间直连的数据面。支持 1 个本地节点或最多 8 个集群节点（含领导者），所有节点使用同一套源代码，分别配置角色、节点 ID、MAC 地址和密钥。

[双 C61 标准基准套件 v2](benchmarks/README.md) 提供手动武装、严格双端配置/速率/协商验证、双串口采集与同口径 AB/BA 性能对照。默认不执行代码 Flash 写入。

## 最新更新（2026-12-31）

[综合内核版本介绍与双 C61 Benchmark](docs/kernel-update-20261231.md)：集成实验性 4 KiB 透明内存与 16 KiB 硬件代码缺页、同址 backing、Footer v3 缓存。双板真实代码冷装与完整重开耗时下降，主机回归 222/222 通过。新 guard 与 Footer **仍为 opt-in 实验，生产默认不变**。复现与硬件授权条件见 [综合测试](docs/kernel-wcode-bench.md) 和 [Footer 实验](docs/footer-backend-experimental.md)。

## 功能与状态

| 能力 | 当前实现 |
| --- | --- |
| 网络 | 可靠单播、加密与认证、重传、分片、去重、优先级调度、ACK/NACK 聚合 |
| 成员与一致性 | 会话启动代次、任期/视图检查、差量 VIEW、全员或可选严格多数（Quorum）就绪策略 |
| 分布式内存 | 默认 256 × 4 KiB 全局逻辑页；每节点 1 MiB 私有 PSRAM 后备池；四个 64 KiB 软件驻留段、逐页独占迁移与只读 Fetch |
| 并发 | 不同页最多 3 笔所有权事务；每节点 3 条 Fetch 和 2 个目录请求槽；同对端控制消息合批 |
| 持久化 | 领导者的归属目录采用 NVS 增量 WAL、组提交和双槽快照；可恢复目录，不保存 RAM 中的业务数据 |
| 分布式代码 | 函数 ID、依赖闭包、ELF32/RV32 离线解析与重定位、校验、缓存和分页请求 |
| 分布式线程 | [按注册函数指针远端 create/join](docs/remote-threads.md)，按值或 WDSM 引用/只读快照返回；兼容原 v1 服务 |
| 运行时与遥测 | 生命周期与事件驱动调度，串口输出迁移、提交、重传、RPC 等指标 |

**边界：** 当前 WDSM 托管对象同页独占写，不支持多个节点同时写同一页的不同字节；Fetch 返回只读副本。Quorum 仍要求领导者在线，任期领导者接口不是自动选主协议；唯一持有者断电后 RAM 数据丢失，无数据副本或自动故障转移。透明取指缺页、固定地址 PMA/XIP 等属于独立实验，不能当作生产固件已经稳定支持的通用动态执行。常规端到端主机测试和交叉编译已通过，实际射频性能、生产部署和物理掉电恢复仍需要实机验证。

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

默认启用 ASan 和 UBSan。激活 ESP-IDF 工具链后 CMake 可找到 `riscv32-esp-elf-gcc`，加入真实 RV32 ELF 重定位测试。无该工具链时不运行这一项，不等于全量 110 项测试。单项测试名称可用 `ctest --test-dir /tmp/willos-host -N` 查看。

### 3. 构建并运行默认本地固件

```bash
idf.py -C firmware -B /tmp/willos-local-idf611 -D SDKCONFIG=/tmp/willos-local-idf611/sdkconfig build

```

默认目标为 ESP32-C61、8 MB Flash，WCODE 默认 16 KiB 硬件 MMU + 共享保护页异常恢复（真实 `mcause=2`）；WCP 默认关闭，普通 WDSM 软件页仍为 4 KiB × 256，PHY 保持 HT20 72.2 Mbps。没有注册代码 manifest 的本地固件不会初始化保护页或代码缓存。生成的 16 KiB manifest 默认为 0x42780000–0x427fffff，64 KiB 旧 manifest 必须重新打包到新的目录。

**部署前务必备份。** 新默认分区表含 `will_trap16`（0x2ec000、16 KiB）及 `will_code16`（0x400000、1 MiB）。旧 `will_trap` / `will_code` 保留，不重解释旧缓存。若已有分区/用户数据覆盖新区域、或设备仍使用旧分区表，不要直接执行 `flash` 或整片擦除；需核对并明确迁移，统一升级全组。详见 [硬件缺页/回退](docs/wcode/mmu16.md)。

需要临时回退时在全新构建目录将最后一个 defaults 改为 `sdkconfig.mmu16`（真实 16 KiB、软件桩）、`sdkconfig.wcode64trap`（64 KiB 共享保护页）、或 `sdkconfig.wcode64`（64 KiB 软件桩）；64 KiB 打包需显式 `--page-size 65536`。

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
| `WILL_MEMBER_QUORUM` | 可选，默认全员同步；开启后允许含领导者的严格多数服务 |
| `WILL_TELEMETRY_PERIOD_MS` | 0 禁用；例如 100 表示最短 100 ms 采样间隔 |

逐板编辑 `config/local/firmware/main/wcp_local_profile.h`（或已有的旧私有头）。模板只是普通 WCP 占位配置，**不能直接用于安全集群**：

- `local_wcp.local_id` 唯一，`secure = true`；为其他每台板配置真实 STA MAC、ID、`encrypted = true` 和 16 字节 LMK，每对设备使用独立、两端一致的密钥。
- `local_radio.channel` 全组一致，并配置实际 16 字节 PMK。生产默认 **802.11n HT20 MCS7 SGI，固定 72.2/72.2 Mbps**（2.4 GHz、20 MHz 信道带宽、0.4 µs 短保护间隔）；P0/数据提交窗口仍为 2/4。该默认适用于所有配对节点数及所配置的合法主信道，单播启动/重连、认证广播及各 lane 使用同一 PHY，不逐帧改速，也不再因单对端自动启用 HT40。生产启动日志应显示 `ESP-NOW PHY control=72.2 Mbps data=72.2 Mbps windows=2/4 mode=fixed`。
- 混合设备或弱信号场景显式开启 **WillOS ESP-NOW transport → WILL_NET_EXPLICIT_PHY_PROFILE**，可选固定24/24（3/3）、54/54（4/4）、6/6（2/2），或旧分层6/24（2/3）。固定HT20选6/6；历史HT40仅显式5/5、主信道6。已有非零 `.profile.control.phy` / `.profile.data.phy` 或 `custom_rate` 继续优先；未显式启用的旧生成 sdkconfig PHY 值不覆盖新生产默认。不自动降速，需全组统一选择。新默认依据 [2026-12-29 双 C61 三组实测](docs/benchmarks/c61-20261229/README.md)：完整54/72.2 Mbps ABBA 中72.2两轮页迁移尾延迟更稳定，HE20三档未显示更强的综合内存表现；54最后一轮长尾、非同期历史对照及双板规模限制因果解释。本次仅更改正式配置与文档，未重新构建或测试正式默认。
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

当前 WCP v8 与 v7 线格式不兼容，**全集群须协调升级**。本版不改变上一版 WAL 持久化格式；历史目录升级及恢复限制见 [事务存储说明](firmware/components/will_txn/README.md)。升级前备份应用数据，保留配置与 NVS 启动代次，不直接清空 NVS 或单独混用旧固件。

| 主题 | 文档 |
| --- | --- |
| 通信、帧格式、安全和状态机 | [WCP 协议](docs/wcp/protocol_spec.md) · [配置约束](docs/wcp/protocol_constraints.md) |
| 地址空间、WDSM 与数据一致性 | [内存模型](docs/memory-model.md) · [地址与 PMA 实验](docs/vmem.md) · [C61 Buddy 双板实测](docs/c61-buddy-lab.md) |
| 函数目录、ELF、分页加载 | [代码加载](docs/code-loading.md) · [分页实验](docs/code-paging.md) · [WCODE 例程](tests/wcp/wcode/README.md) · [WCP 与 WCODE Flash V3](docs/wcp/flash-v3.md) |
| 固件生命周期、模块与应用 | [运行时](docs/runtime.md) · [组件索引](firmware/components/README.md) |
| 主机回归、板级实验与实测计划 | [测试说明](tests/wcp/README.md) · [实机基准模板](docs/wcp/benchmark_report.md) |
| 透明内存阶段 1（实验，不是 C61 默认） | [实施与单板探针操作说明](docs/transparent-stage1.md) |
| 开发进度与历史方案 | [实施状态](docs/implementation-status.md) · [历史规划](docs/archive/planning/README.md) |
