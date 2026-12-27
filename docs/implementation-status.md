# WillOS 实施状态

任务编号以工作区的 main_plan.md 为准。仓库内早期 plans/ 文件保留历史编号。组件继续使用 firmware/components/ 布局。计划中的 will_comm 对应 will_net、will_protocol 和 will_rpc。will_cluster 对应 will_member 及其 WCP 会话和 will_txn 事务支持。

| 任务 | 状态 | 证据或依赖 |
| --- | --- | --- |
| T00 仓库审计和基线 | [x] | feat/wcp 基线 9509631。WSL Ubuntu-24.04，ESP-IDF v5.5.4，目标 esp32c61。15 项 CTest 通过。firmware/.cache/ 是已有未跟踪索引 |
| T01 硬件与接口 | [!] | Flash、PSRAM、任务阻塞及可选取指探针可编译，待 C61 实机采集 |
| T02 公共类型 | [x] | will_common 独立头文件，WCP 编解码沿用原格式 |
| T03 WCP 通信 | [x] | 内存传输通过重传、去重、分片、背压和错误处理测试，ESP-NOW 后端完成交叉编译 |
| T04 成员管理 | [x] | 任期领导者与可选多数派视图，旧 Epoch 拒绝、掉线、重新加入和同步通过模拟测试 |
| T05 调度和资源 | [~] | 放置策略通过主机测试。FreeRTOS 调度探针已交叉编译，暂停、恢复和负载采样待上板 |
| T06 全局逻辑地址 | [x] | 16 页逻辑地址空间，CAS 申请和释放，地址边界、同页竞争、旧视图、丢票和重放通过主机验证 |
| T07 WDSM 权证 | [x] | 物理所有者范围权证、H/R/W/T、版本和启动代次隔离通过主机测试 |
| T08 WDSM 数据访问 | [x] | 端点直连、按需获取、有限缓存、脏范围写回及丢确认后重试通过主机验证 |
| T09 WCODE 目录 | [x] | ELF 元数据生成、函数与代码单元查询、版本和 ABI 校验、依赖闭包通过测试 |
| T10 ELF 与重定位 | [~] | C61 ELF32/RISC-V 样本已在主机通过摘要、解析和重定位验证，实机执行依赖 T01 |
| T11 代码缓存与映射 | [~] | 驻留、引用保护、映射失败及解除失败的状态已通过主机测试，生产硬件后端待映射验证 |
| T12 异常驱动加载 | [!] | 可选探针记录 SDK 原有 panic 的异常原因，线程挂起和原指令重试仍需实机证据 |
| T13 远程线程 | [~] | 内置入口的准入、创建、完成通知、查询、回收和重放通过主机测试，FreeRTOS 远程运行待上板 |
| T14 Runtime | [~] | 单节点调度、主从启动同步、代码块提供、状态回退及失败回收通过主机测试，待上板 |
| T15 集成与测量 | [!] | BENCH_RUNTIME 复用正式 Runtime 验证页面、写回和远程线程；实际无线、执行映射和实测性能待采集 |

## 2026-12-19 共享内存更新

WCP v5 由任期领导者授权、端点直接迁移托管对象，见 [内存模型](memory-model.md)。主机回归入口为 [tests/wcp](../tests/wcp/README.md)。[PMA 单板实验](vmem.md)通过 64 次跨任务访存重试。板级无线传输及 NVS 断电恢复仍待实测。

## 2026-12-27 WCP v5 回归

- 修复异速发送窗口的控制帧饥饿、Quorum 中未确认 VIEW 的成员计数、旧周期钩子空转及首份快照损坏的 WAL 恢复边界。
- GCC 14.2 主机回归 94/94（含官方 RV32 ELF 样本）；新增或更新的 5 个重点用例各重复 20 次均通过。ASan、UBSan 已开启，云环境因 ptrace 限制关闭 LeakSanitizer。
- 官方 ESP-IDF v5.5.4 下分别交叉编译 ESP32-C61 默认本地固件和启用 WCP、集群、Quorum、100 ms 遥测的固件，均成功生成 BIN。仅验证构建，不涉及烧录、射频压力测试或物理断电测试；编译产物未纳入仓库。
- WCP v5 线格式不兼容 v4，部署时须统一升级所有节点。

## 2026-12-27 共享内存并发和背压回归

在保持 3 个全局所有权事务槽、每节点 3 个 Fetch 请求槽、每节点 2 个目录调用槽及 WCP v5 线格式不变的前提下，优化控制消息轮转与延期发送、接收端 Fetch 描述符排队和同轮 WAL 组提交。以 `aa1636bf` 为基线，在相同 8 节点内存传输模型和 1470 B 帧预算下：

| 用例 | 旧版成功 | 优化后 |
| --- | --- | --- |
| 21 笔 4 KiB 同一持有者 Fetch | 3/21，12 KiB | 21/21，84 KiB，虚拟 557 ms |
| 三笔不同页 4 KiB 迁移 + 21 笔 4 KiB Fetch | 0/3、2/21，8 KiB | 3/3、21/21，96 KiB，峰值 3 个 PREPARING；虚拟迁移 197 ms，读取 648 ms |
| 相同混合压力通过运行时入口 | 未测 | 3/3、21/21，峰值 3；虚拟迁移 199 ms，读取 648 ms |
| 同一轮 3 个就绪目录变更，未跨快照边界 | 3 次后端 commit | 1 次原子组 WAL commit |

官方 RV32 编译器生成的调试类型显示每个接收延期描述符 64 B，24 个固定槽共 1536 B（本机槽闲置，实际最多 21 个远端请求），没有增设大载荷缓冲。持久化仍由 leader 同步执行，同轮可减少调用，不改变同页独占和任期约束。组 WAL v2 兼容读取 v1；写入 v2 后不能直接降级旧固件。

GCC 14.2 主机 ASan/UBSan 全量 101/101（含 ELF），重点七场景各重复 20 次，140/140。云环境因 ptrace 限制关闭 LSan。官方 ESP-IDF v5.5.4 ESP32-C61 默认固件及 WCP+集群+Quorum+100 ms 遥测均交叉编译成功；集群 BIN 809856 B，2 MiB 应用分区剩余约 61%。时间均为模拟时钟，不可当作无线实测；未烧录，射频、真实 NVS 断电与板级性能仍待验证。

## 复现

- 主机逻辑和故障注入使用 `cmake -S tests/wcp -B ~/will-host -DCMAKE_BUILD_TYPE=Debug`、`cmake --build ~/will-host -j6` 和 `ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 ctest --test-dir ~/will-host --output-on-failure`。
- ESP-IDF v5.5.4 交叉构建验证使用 `idf.py -C firmware -B ~/will-cluster-build build`、`idf.py -C tests/wcp/esp32c61 -B ~/will-board-build build` 和 `idf.py -C tests/wcp/port -B ~/will-port-sched build`。主固件验证了本地默认配置和启用 WCP 集群的配置。
- 板级探针说明见 [T01 探针](../tests/wcp/port/README.md)。无线与故障记录见 [板级例程](../tests/wcp/esp32c61/README.md)。实机测试待设备到位。

- 主机在 ESP-IDF 工具链已激活时一并编译 RV32 样本并执行 `wcode_elf`。也可在配置 CMake 时传入 `-DWCODE_RISCV_CC=/path/to/riscv32-esp-elf-gcc`。2026-12-12 复测包含 42 项 CTest，GCC 13 调试构建连续运行三次，Clang 16 优化构建运行一次，均通过 ASan 和 UBSan。新增用例覆盖轮询延迟、过期响应、跨优先级分片、去重窗口和页面重新绑定，见 [WCP 主机测试](../tests/wcp/README.md)。
- 可选取指探针在独立构建目录编译，避免复用现有 sdkconfig。参数和记录项见探针说明。
