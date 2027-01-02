# WillOS

**面向资源受限嵌入式设备的轻量级分布式计算与控制系统**

WillOS 基于 ESP-IDF / FreeRTOS，面向 ESP32-C61（N8R2），通过自定义的 WillOS Communication Protocol（WCP v8）在 ESP-NOW 上直连通信，不依赖 IP 路由器。系统提供分布式共享内存、按需代码分页、远程线程、同步和互斥服务。

## 当前版本 · 2027-01-03

本次内核更新聚焦多节点低延迟、短控与数据公平调度、页所有权回执回收，以及有界的并发缺页与传输实验。完整设计、默认策略、各轮实测、负结果与后续计划见 [本轮更新说明](docs/kernel-update-20270103.md)。

在固定 HT20 72.2 Mbps、同一镜像的三 C61 对照中，每工况每臂 100 批：

| RAM 页迁移负载 | 原策略均值 | 新候选均值 | 变化 |
| --- | ---: | ---: | ---: |
| 单页三节点轮转 | 34.880 ms | **24.592 ms** | −29.5% |
| 六页环形 | 94.564 ms | **78.203 ms** | −17.3% |
| 六页 + 信号/锁 | 125.829 ms | **112.503 ms** | −10.6% |

轮转单页 P95 50.072 → 32.945 ms，六页环等效吞吐 253.80 → 306.90 KiB/s。固定对和双节点混载的尾延迟仍可能回退，因此隐式 TRANSFER ACK 仅在安全 Peer-pages 配置的 3+ 节点 roster 自动启用；双节点保留原 ACK 策略。

主机 ASan/UBSan 回归 316/316，实际双/三节点生产配置与本地配置构建通过。数据为指定工作负载的 RAM 实测，不代表九节点无线并发硬实时或代码冷加载性能。[完整记录及数据](docs/wcp-latency-iterations-20270103.md) · [复现夹具](tests/threeboard/README.md)

## 架构和能力

```mermaid
flowchart TD
    APP["应用 / FreeRTOS 任务"] --> RT["will_runtime · 生命周期 / owner 调度"]
    RT --> DSM["will_wdsm · 共享内存"]
    RT --> CODE["will_wcode · 分页代码"]
    RT --> TH["will_dthread / will_dsync · 线程与同步"]
    DSM --> DIR["will_gaddr / will_txn / will_member · 目录、事务、成员"]
    DSM --> RPC["will_rpc · 请求 / 幂等重放"]
    CODE --> RPC
    TH --> RPC
    DIR --> NET["will_net / will_protocol · WCP"]
    RPC --> NET
    NET --> RADIO["ESP-NOW · 单共享无线信道"]
```

| 能力 | 当前实现 |
| --- | --- |
| 网络与成员 | 可靠认证单播、分片重组、重传、优先级、增量视图、可选 Quorum |
| 共享内存 | 256 × 4 KiB 全局逻辑页；每节点 1 MiB PSRAM 后备池；独占所有权迁移与只读 Fetch |
| 代码与线程 | 16 KiB 受控硬件代码缺页、Footer 缓存、ELF32/RV32 离线打包、远端 create/join、数据与引用返回 |
| 同步与事务 | 分布式信号/FIFO 互斥；目录 NVS 增量 WAL、双槽快照、幂等重放 |
| 平台与诊断 | PMA/MMU 保护、单 owner 异步调度、遥测和有界微秒 Trace |

普通 P2P 迁移的数据面直接在持有者与目标之间通信；领导者仍承担成员/租约和权威分配目录。传统协调事务路径保留。单无线电实际发帧仍串行。每页最多一个写所有者；旧源未确认时冻结，不抢占离线所有者。不包含自动选主、RAM 副本容灾或任意不可信应用隔离。默认生产支持本地单节点或 2–8 节点集群；九节点配置经过主机模拟，不等于九板实测。

## 构建与配置

工具链：ESP-IDF **v6.1.1**（官方 tag 051e4c4eb20346e043cdd47bc388fde75ff8af63）与 ESP32-C61 GCC 15.2.0，CMake ≥ 3.22.1，建议 Python 3.12。Linux/WSL2 示例：

```bash
sudo apt install git build-essential cmake python3 libssl-dev
git clone --branch willos-network-update https://github.com/LieWill/WillOS.git
cd WillOS
# 将已安装的完整官方 SDK 准备为独立的 WillOS SDK；目标路径应不存在。
tools/prepare-c61-sdk.sh ~/esp/esp-idf-v6.1.1 ~/esp/esp-idf-v6.1.1-willos
. ~/esp/esp-idf-v6.1.1-willos/export.sh
cmake -S tests/wcp -B /tmp/willos-host -DCMAKE_BUILD_TYPE=Debug -DWCP_SANITIZE=ON -DWILL_TEST_NINE=ON
cmake --build /tmp/willos-host -j
ctest --test-dir /tmp/willos-host --output-on-failure
idf.py -C firmware -B /tmp/willos-local -D SDKCONFIG=/tmp/willos-local/sdkconfig build
```

默认本地固件关闭 WCP；默认 16 KiB 硬件代码缺页需要准备脚本安装的 SDK 补丁，旧 64 KiB 软件桩可独立回退。激活 RV32 工具链后主机测试还可检查实际 ELF 重定位。网络交叉编译无需真实密钥或设备：

```bash
idf.py -C firmware -B /tmp/willos-cluster -D SDKCONFIG=/tmp/willos-cluster/sdkconfig \
  -D 'SDKCONFIG_DEFAULTS=../config/profiles/firmware/sdkconfig.defaults;../config/profiles/firmware/sdkconfig.cluster;../config/profiles/wdsm-transparent-pages.defaults' build
```

配置统一在 [config/](config/README.md)：Kconfig、预设、分区及私有配置模板。修改公开配置后执行 `python config/sync_legacy.py --sync` 同步兼容副本。

真实集群应为每板设置唯一 ID、相同领导者和 roster、共同频道及加密与认证参数；私有配对配置使用 [模板](config/templates/firmware/main/wcp_local_profile.h.example)，不提交密钥。默认固定 2.4 GHz HT20 MCS7 SGI 72.2 Mbps，控制/数据窗 2/4。安全 Peer-pages 集群启用公平短控、回执事件唤醒及精确回执回收；3+ roster 自动协商 TAKEN ACK，2 节点默认不启用该隐式 ACK。其余实验策略见更新说明。

**升级前备份并核对实板分区。** WCP v8 与旧 v7、透明布局 7 与旧布局 6 不能混用，集群需协调升级。16 KiB 代码包需匹配 MMU 几何；新装支持独立 Footer 分区，旧板不应盲刷分区表、清空 NVS 或重解释旧缓存。[部署与回退](docs/footer-production.md) · [MMU 硬件/软件回退](docs/wcode/mmu16.md)

## 应用开发与测试

应用在 `firmware/main` 注册，通过 `will_runtime_post` 投递至单 owner；阻塞等待只在独立应用任务中。使用 `will_mem_alloc/free` 分配逻辑页、`will_mem_acquire` 迁移所有权、`will_mem_read/write` 本地访问、`will_mem_fetch` 获取只读副本。异步 API 受理不等于完成，以回调为准；超时不代表未执行，不盲目重发事务。

- [组件索引](firmware/components/README.md) · [运行时](docs/runtime.md) · [内存模型](docs/memory-model.md)
- [远端线程](docs/remote-threads.md) · [同步与互斥](firmware/components/will_dsync/README.md) · [代码加载](docs/code-loading.md)
- [WCP 协议](docs/wcp/protocol_spec.md) · [协议约束](docs/wcp/protocol_constraints.md) · [工程命名规范](docs/工程目录结构规范.md)
- [主机测试](tests/wcp/README.md) · [双 C61 标准 Full20 基准](benchmarks/README.md) · [三板 RAM 基准](tests/threeboard/README.md)
- [透明内存与 Footer](docs/kernel-stage2.md) · [历史更新（12-31）](docs/kernel-update-20261231.md) · [历史更新（01-01）](docs/kernel-update-20270101.md) · [基准索引](docs/benchmarks/README.md)

仓库目录：`config/` 集中配置，`firmware/main` 应用入口，`firmware/components/` 内核模块，`tests/` 回归及实机夹具，`tools/willpack/` 代码打包，`docs/` 设计与更新记录。
