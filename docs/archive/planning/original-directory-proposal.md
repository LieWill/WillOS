# WillOS 工程目录结构规范 V1.0

建议采用 **ESP-IDF 组件化构建 + 分层模块设计 + 硬件与系统逻辑分离** 的工程结构。

所有节点使用同一套固件，不设置 `master` 和 `worker` 专用代码目录。节点在运行时根据资源和任务需求承担不同职责。

## 1. 整体工程目录

```text
WillOS/
├── firmware/                  # ESP-IDF 固件工程
│   ├── CMakeLists.txt
│   ├── sdkconfig.defaults
│   ├── sdkconfig.defaults.esp32c61
│   ├── partitions.csv
│   │
│   ├── main/                  # 系统启动入口
│   │   ├── CMakeLists.txt
│   │   └── app_main.c
│   │
│   └── components/
│       ├── will_common/       # 公共基础设施
│       ├── will_port/         # 硬件与底层系统适配
│       ├── will_kernel/       # 本地操作系统内核
│       ├── will_mm/           # 本地内存管理
│       ├── will_net/          # 网络通信
│       ├── will_protocol/     # 公共通信协议定义
│       ├── will_rpc/          # 远程请求与响应
│       ├── will_member/       # 分布式成员管理
│       ├── will_txn/          # 分布式事务
│       ├── will_gaddr/        # 全局逻辑地址管理
│       ├── will_wdsm/         # 分布式共享内存
│       ├── will_wcode/        # 分布式代码加载
│       ├── will_dthread/      # 分布式线程管理
│       └── will_runtime/      # 系统服务初始化及应用接口
│
├── tools/                     # 主机端开发工具
│   ├── willpack/              # ELF 分析与代码打包工具
│   ├── willctl/               # 节点管理工具
│   └── scripts/               # 编译、烧录与部署脚本
│
├── tests/
│   ├── unit/                  # 单元测试
│   ├── integration/           # 模块集成测试
│   ├── distributed/           # 多节点测试
│   ├── fault/                 # 故障注入测试
│   └── benchmark/             # 性能测试
│
├── examples/                  # 示例应用
├── docs/                      # 系统设计与协议文档
├── README.md
├── .gitignore
└── .clang-format
```

ESP-IDF 原生支持这种组件化结构，每个组件可以独立声明源文件、公开头文件、私有头文件和依赖关系。[— ESP-IDF Programming Guide latest documentation](https://docs.espressif.com/projects/esp-idf/en/latest/esp32c61/api-guides/build-system-v2/creating-component.html?utm_source=chatgpt.com)

---

## 2. 各组件详细文件划分

### 2.1 `will_common`：公共基础设施

| 文件 | 职责 |
|---|---|
| `types.h` | 公共数据类型 |
| `error.h` | 统一错误码 |
| `config.h` | 系统公共配置 |
| `bitmap.c` | 位图数据结构 |
| `list.c` | 链表 |
| `ringbuffer.c` | 环形缓冲区 |
| `hash.c` | 哈希表及哈希计算 |
| `log.c` | 日志管理 |

### 2.2 `will_port`：硬件适配层

```text
will_port/
├── include/willos/port/
├── src/
│   └── esp32c61/
│       ├── cpu.c
│       ├── context.S
│       ├── trap.c
│       ├── irq.c
│       ├── timer.c
│       ├── mmu.c
│       ├── cache.c
│       ├── flash.c
│       └── psram.c
└── CMakeLists.txt
```

该组件应当封装所有芯片相关操作，尤其是：

- RISC-V 异常与上下文切换。
- MMU 映射管理。
- Cache 同步。
- Flash、PSRAM 访问。
- 硬件中断与定时器。

其他组件原则上不直接操作硬件寄存器。

### 2.3 `will_kernel`：本地操作系统内核

| 文件 | 职责 |
|---|---|
| `thread.c` | 本地线程管理 |
| `scheduler.c` | 本地线程调度 |
| `context.c` | 线程上下文管理 |
| `waitqueue.c` | 线程等待队列 |
| `event.c` | 事件通知 |
| `mutex.c` | 互斥锁 |
| `semaphore.c` | 信号量 |
| `timer.c` | 软件定时器 |
| `fault.c` | 异常分发与处理 |

### 2.4 `will_mm`：本地内存管理

| 文件 | 职责 |
|---|---|
| `heap.c` | 本地堆内存管理 |
| `page.c` | 物理页面分配 |
| `mapping.c` | 逻辑地址与本地物理地址映射 |
| `region.c` | 内存区域管理 |
| `flash_pool.c` | Flash 存储块管理 |
| `psram_pool.c` | PSRAM 存储块管理 |

## 3. 分布式通信组件

### 3.1 `will_net`：网络通信

```text
will_net/
├── include/willos/net/
├── src/
│   ├── wifi.c
│   ├── discovery.c
│   ├── packet.c
│   ├── transport.c
│   ├── reliable.c
│   ├── fragment.c
│   └── flow_control.c
└── CMakeLists.txt
```

负责 Wi-Fi 网络接入、节点发现、数据包收发、可靠传输、分片重组及流量控制。

### 3.2 `will_protocol`：协议定义

| 文件 | 职责 |
|---|---|
| `header.h` | 公共消息头 |
| `message_id.h` | 消息类型编号 |
| `codec.c` | 公共序列化与反序列化 |
| `version.h` | 协议版本定义 |

### 3.3 `will_rpc`：远程请求

| 文件 | 职责 |
|---|---|
| `request.c` | 请求发起 |
| `response.c` | 响应处理 |
| `dispatch.c` | 服务消息分发 |
| `pending.c` | 未完成请求管理 |
| `timeout.c` | 请求超时处理 |

### 3.4 `will_member`：成员管理

| 文件 | 职责 |
|---|---|
| `node.c` | 节点身份与信息 |
| `membership.c` | 成员状态表 |
| `heartbeat.c` | 心跳及掉线检测 |
| `join.c` | 节点加入网络 |
| `view.c` | 成员视图一致性管理 |
| `recovery.c` | 节点重新加入与状态同步 |

### 3.5 `will_txn`：分布式事务

| 文件 | 职责 |
|---|---|
| `transaction.c` | 事务生命周期 |
| `prepare.c` | 事务准备及资源预留 |
| `commit.c` | 事务提交 |
| `abort.c` | 事务撤销 |
| `conflict.c` | 并发事务冲突处理 |
| `recovery.c` | 未完成事务恢复 |

---

## 4. 分布式内存与代码核心组件

### 4.1 `will_gaddr`：全局逻辑地址管理

```text
will_gaddr/
├── include/willos/gaddr/
├── src/
│   ├── address_space.c
│   ├── page_bitmap.c
│   ├── page_table.c
│   ├── claim.c
│   ├── release.c
│   ├── directory.c
│   └── recovery.c
└── CMakeLists.txt
```

该组件独立管理全局逻辑地址的占用、释放和归属，不负责实际数据的读取或写入。

### 4.2 `will_wdsm`：分布式共享内存

```text
will_wdsm/
├── include/willos/wdsm/
├── src/
│   ├── wdsm.c
│   ├── allocation.c
│   ├── access.c
│   ├── ownership.c
│   ├── certificate.c
│   ├── cache.c
│   ├── fetch.c
│   ├── writeback.c
│   ├── consistency.c
│   ├── merge.c
│   ├── protocol.c
│   └── recovery.c
└── CMakeLists.txt
```

| 核心文件 | 职责 |
|---|---|
| `ownership.c` | 字节范围所有权管理 |
| `certificate.c` | 所有权权证的申请、授予与回收 |
| `cache.c` | 远程内存本地缓存 |
| `fetch.c` | 远程数据懒加载 |
| `writeback.c` | 修改数据写回 |
| `consistency.c` | 数据一致性管理 |
| `merge.c` | 不同所有者修改范围的合并 |
| `recovery.c` | 掉线后的内存访问限制与恢复 |

### 4.3 `will_wcode`：分布式代码加载

```text
will_wcode/
├── include/willos/wcode/
├── src/
│   ├── wcode.c
│   ├── catalog.c
│   ├── dependency.c
│   ├── loader.c
│   ├── fault.c
│   ├── relocation.c
│   ├── mapping.c
│   ├── cache.c
│   ├── integrity.c
│   └── protocol.c
└── CMakeLists.txt
```

| 核心文件 | 职责 |
|---|---|
| `catalog.c` | 全局代码目录 |
| `dependency.c` | 函数依赖关系管理 |
| `loader.c` | 远程代码请求与加载 |
| `fault.c` | 代码缺失异常处理 |
| `relocation.c` | 代码重定位 |
| `mapping.c` | 代码地址映射 |
| `cache.c` | 本地代码驻留与淘汰 |
| `integrity.c` | 代码完整性及版本校验 |

这里的 `mapping.c` 负责管理**代码映射策略**，实际 MMU 硬件操作仍由 `will_port/mmu.c` 完成。

### 4.4 `will_dthread`：分布式线程管理

| 文件 | 职责 |
|---|---|
| `dthread.c` | 分布式线程公开接口 |
| `registry.c` | 全局线程登记表 |
| `resource.c` | 节点资源信息 |
| `placement.c` | 远程执行节点选择 |
| `spawn.c` | 远程线程创建 |
| `lifecycle.c` | 远程线程生命周期 |
| `protocol.c` | 分布式线程通信协议 |

### 4.5 `will_runtime`：系统运行时

| 文件 | 职责 |
|---|---|
| `init.c` | 系统初始化 |
| `services.c` | 系统服务任务注册 |
| `config.c` | 运行时配置 |
| `runtime.c` | 系统生命周期 |
| `api.c` | 对应用程序提供统一接口 |

---

## 5. 组件内部统一结构

所有组件采用相同的组织规范，以 `will_wdsm` 为例：

```text
will_wdsm/
├── CMakeLists.txt
├── Kconfig
├── include/
│   └── willos/
│       └── wdsm/
│           ├── wdsm.h
│           ├── ownership.h
│           └── types.h
├── private/
│   ├── wdsm_internal.h
│   └── cache_internal.h
├── src/
│   ├── wdsm.c
│   ├── ownership.c
│   └── cache.c
└── README.md
```

| 目录 | 规范 |
|---|---|
| `include/` | 允许其他组件调用的公开接口 |
| `private/` | 仅供组件内部使用的头文件 |
| `src/` | 具体实现 |
| `Kconfig` | 组件可配置参数 |
| `CMakeLists.txt` | 组件构建和依赖声明 |

例如：

```cmake
idf_component_register(
    SRCS
        "src/wdsm.c"
        "src/ownership.c"
        "src/cache.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "private"
    PRIV_REQUIRES
        will_kernel
        will_gaddr
        will_rpc
        will_mm
)
```

---

## 6. 组件依赖关系

```mermaid
flowchart TD
    A[will_runtime] --> B[will_dthread]
    B --> C[will_wdsm]
    B --> D[will_wcode]
    C --> E[will_gaddr]
    E --> F[will_txn]
    F --> G[will_member]
    C --> H[will_rpc]
    D --> H
    G --> I[will_net]
    H --> I
    C --> J[will_mm]
    D --> J
    J --> K[will_port]
    C --> L[will_kernel]
    D --> L
    L --> K
    I --> K
```

**最重要的设计原则是避免循环依赖。**

例如，`will_wcode` 可以调用内核的线程阻塞与唤醒接口，但 `will_kernel` 不应该直接依赖 `will_wcode`。代码异常应当通过异常处理回调注册机制完成分发。

`will_common` 作为公共基础组件，可以被各层使用。

## 7. 主机端代码打包工具

由于 WillOS 需要根据函数依赖进行代码分发，因此主机端工具也是项目的重要组成部分。

```text
tools/willpack/
├── main.py
├── elf_parser.py
├── symbol_table.py
├── dependency_graph.py
├── code_layout.py
├── relocation.py
├── manifest.py
└── packager.py
```

| 文件 | 职责 |
|---|---|
| `elf_parser.py` | 解析编译生成的 ELF 文件 |
| `symbol_table.py` | 提取函数及符号信息 |
| `dependency_graph.py` | 构建函数依赖图 |
| `code_layout.py` | 分配全局代码地址及组织代码块 |
| `relocation.py` | 提取及转换重定位信息 |
| `manifest.py` | 生成代码目录与元数据 |
| `packager.py` | 生成可供节点加载的代码包 |

## 8. 代码命名规范

| 项目 | 规范 | 示例 |
|---|---|---|
| 组件名 | `will_模块` | `will_wdsm` |
| 文件名 | 小写下划线 | `page_bitmap.c` |
| 公开函数 | `will_模块_操作` | `will_wdsm_read()` |
| 数据类型 | 小写加 `_t` | `will_page_t` |
| 宏和常量 | 大写下划线 | `WILL_PAGE_SIZE` |
| 错误码 | `WILL_ERR_` | `WILL_ERR_TIMEOUT` |
| 配置项 | `CONFIG_WILL_` | `CONFIG_WILL_MAX_NODES` |
| 线程状态 | `WILL_THREAD_` | `WILL_THREAD_WAIT_CODE` |

## 9. 推荐开发顺序

| 阶段 | 组件 |
|---|---|
| 1 | `will_common`、`will_port` |
| 2 | `will_kernel`、`will_mm` |
| 3 | `will_net`、`will_protocol`、`will_rpc` |
| 4 | `will_member`、`will_txn` |
| 5 | `will_gaddr` |
| 6 | `will_wdsm` |
| 7 | `willpack`、`will_wcode` |
| 8 | `will_dthread` |
| 9 | `will_runtime`、集成测试 |

建议将上述结构作为 WillOS 的第一版工程规范。这是一份目标目录结构，并不意味着初期必须一次性创建所有源文件。后续按照组件逐步实现即可。

此外，目前将 ESP-IDF 作为构建和硬件支持平台，但不预先决定 WillOS 本地调度器与 FreeRTOS 的具体集成方式；这一部分应在 `will_port` 和 `will_kernel` 的接口设计阶段单独确定。