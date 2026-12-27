# WillOS 地址分区和指针访问

## 每块设备都有独立的本地区

| 用途 | 存储与容量 | 访问规则 |
| --- | --- | --- |
| 主任务、WCP、业务线程栈 | 内部 SRAM，WCP 栈 8192 字节，业务栈按注册配额 | 线程所在节点创建和回收，永不迁移 |
| 私有堆 | 内部 SRAM 的静态 BSS，默认 4 × 4096 字节 | 直接使用本机指针，离线可用 |
| 普通堆 | 由本机 IDF 管理 | 不参与全局目录。PSRAM 实验配置使用 CAPS_ALLOC，普通 malloc 保留给本机内部堆 |
| 分布式对象 | 256 个逻辑页，每页4096字节；每节点1 MiB PSRAM 后备池 | 四个软件驻留段；只有该全局目录中的页按需迁移 |
| PSRAM 实验模式 | 16 个硬件页替代普通对象后端，64 KiB 页共需 1 MiB 连续空间 | 每节点预留整个窗口，按实际声明的字节数传输 |

默认共享逻辑区间为半开区间 [base, base + 256 × 4096)。旧固定窗口实验使用自己的资源数。创建目录时拒绝与片内 DRAM [0x40800000, 0x40850000) 或私有堆相交的范围。不同节点可以有数值相同的本地地址，含义仅限本机。不得把本地指针放进远程线程参数或跨设备对象。远端需要引用对象时传 will_mem_ref_t。

WillOS 的 xTaskCreate 路径沿用 IDF 内部 RAM 分配器，调度器按内部 RAM 的最大空闲块检查栈预算。主任务、WCP 任务和业务任务检查栈上局部变量的位置。栈不占用私有堆槽。普通模式下任务栈仍与普通动态分配竞争剩余内部 RAM，创建可能失败。

```c
#include "willos/mm/local.h"

int *value = will_local_alloc(sizeof *value);
if (value) {
    *value = 42;
    *value += 10;
    will_local_free(value);
}
```

CONFIG_WILL_LOCAL_SLOTS 允许 1 至 8 个槽。每次占一整槽，返回清零内存。超额、零长度或超过 4096 字节均返回 NULL。私有堆不会自动转用共享页，WDSM 也不会借用私有槽。调用者负责同步读写并在释放后丢弃指针。

## 板端受控访问

应用在 WCP 所属任务上使用 [will_vmem_access](../firmware/components/will_wdsm/include/willos/wdsm/memory.h)。先通过 will_mem_alloc 获得已提交引用，访问时自动发起取得所有权的操作。本地命中可同步回调。异步操作必须保持 ctx 有效。提交后再次核对代次、归属和实际缓冲区。

```c
static void add_ten(will_status_t result, void *data, uint32_t bytes, void *ctx) {
    (void)ctx;
    if (result == WILL_OK && bytes >= sizeof(int)) {
        int *p = data;
        *p += 10;
    }
}

// 在服务任务中调用，检查返回值。非 WILL_OK 时不会回调。
will_status_t request_add(will_wdsm_memory_t *memory, will_mem_ref_t ref) {
    return will_vmem_access(memory, ref, 5000, add_ten, NULL);
}
```

只在回调期间使用指针，禁止保存、跨任务传递、阻塞或递归轮询。普通模式中逻辑地址与回调地址无关。释放使用 will_mem_free。裸指针没有分配代次，地址复用后旧指针可能指向另一对象。

## ESP32-C61 实验配置

使用当前普通固件基线 ESP-IDF v6.1.1（不应用实验补丁），从仓库根目录使用独立构建目录。先配置与原集群相同的 Peer、密钥和成员名册。

```sh
idf.py -C firmware -B /tmp/will-psram-idf611 -D IDF_TARGET=esp32c61 \
    -D SDKCONFIG=/tmp/will-psram-idf611/sdkconfig \
    -D 'SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.psram' build
```

[实验配置](../firmware/sdkconfig.psram) 启用 SPIRAM_USE_CAPS_ALLOC 和 WILL_PSRAM_WINDOW。初始 WILL_PSRAM_BASE 仅用于探测。首次启动查找 will_mmu 的 PSRAM window 日志。只有各板均得到相同且对齐的地址，才将其设为全组 WILL_PSRAM_BASE 并重新构建。检查所有板的页大小、基址和固件一致，当前协议不会自动协商这些参数。地址不同、内存不足或物理页校验失败时停止集群初始化。不能将不同布局的旧目录直接带入实验组。

[IDF MMU API](https://docs.espressif.com/projects/esp-idf/en/v6.1.1/esp32c61/api-reference/system/mm.html) 由驱动选择映射地址。WillOS 检查已有 PSRAM 映射，每页通过 esp_mmu_vaddr_to_paddr 验证目标和对齐。源投票前与目标报告就绪前执行缓存同步。SDK 的 soc/esp32c61/include/soc/ext_mem_defs.h 定义 512 个共享表项，包含 Flash 等已有占用。当前构建页长为 64 KiB。

普通 sdkconfig.psram 保留 IDF 映射，will_mem_faultable 返回 false。普通模式只允许服务回调内使用指针。单独撤销 MMU 映射不能可靠拿到精确、可重试的读写异常。

## C61 PMA 实验模式

[配置](../firmware/sdkconfig.pma) 使用四个独立的目录项，每个对象独占一个自然对齐的 256 KiB 区域，覆盖 4 个 64 KiB MMU 页。旧 v5.5.4 实验的完整固件预期窗口为 [0x420C0000, 0x421C0000)，当时 Flash 只读段结束于 0x420A9524；这是历史构建值，并非 v6.1.1 固定布局保证。固件大小、SDK 与分配顺序都会改变实际基址，必须使用本次 ELF/map 及各板启动日志重新核对。每块板都预留 1 MiB PSRAM，传输长度仅为对象声明长度。也可统一选用 64 或 128 KiB 区域，重新核对基址。PMA 按 CPU 可见地址匹配，底层 MMU 页无需物理相邻。栈、私有堆和内核元数据留在本机。小对象也独占区域，若聚合多个字段，必须接受一同迁移。

普通生产配置有 256 项，旧固定 PSRAM/Buddy 实验有 16 项，旧 PMA 配置有 4 项，快照和 NVS 目录长度不同。部署在独立测试集群，所有成员使用同一配置和新目录。禁止混用，切换模式前先备份已有数据。原版 SDK 将 MSPI 锁在 PMA7，低优先级规则无法覆盖。当前实验使用官方 ESP-IDF v6.1.1 的**独立副本**和已有专用补丁（[分页实验](code-paging.md) 共用该补丁）。不要对普通固件 SDK 应用补丁，不要叠加旧 v5.5.4 实验补丁。应用前检查版本和补丁，随后在同一 SDK 下全新构建引导程序和应用。

```sh
sdk="$HOME/esp/esp-idf-v6.1.1-pma-lab"
# 确认独立副本 HEAD 为官方 v6.1.1，且尚未应用补丁
git -C "$sdk" apply --check "$PWD/firmware/patches/esp-idf-v6.1.1-c61.patch"
git -C "$sdk" apply "$PWD/firmware/patches/esp-idf-v6.1.1-c61.patch"
. "$sdk/export.sh"
b="$HOME/wp-firmware-idf611-build"
idf.py -C firmware -B "$b" -D IDF_TARGET=esp32c61 -D SDKCONFIG="$b/sdkconfig" \
    -D 'SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.pma' build
```

补丁将宽范围规则移到 PMA15。启动时检查该规则、PMA7/12/13/14 的空闲状态、各 MMU 页的目标和窗口基址。启用 NAPOT 后再校验地址读回值。配置不符时窗口创建失败。没有自动回退到无保护指针。

### 在业务任务中读写

服务任务提交分配后，将有效的引用传给业务任务。服务任务必须持续轮询 WCP。每次进入 will_vmem_run 会向服务任务核验引用，已在本地的对象可在函数体内反复直接访问。远端对象直到实际触碰才申请所有权。

```c
#include "willos/wdsm/memory.h"

static void increment(void *data, uint32_t bytes, void *ctx) {
    (void)ctx;
    if (bytes >= sizeof(int)) {
        int *p = data;
        *p += 10;
    }
}

will_status_t update(will_wdsm_memory_t *memory, will_mem_ref_t ref) {
    return will_vmem_run(memory, ref, 30000, increment, NULL);
}
```

- 仅允许一条业务任务在一个对象上进入此作用域，竞争返回 WILL_ERR_BUSY。服务任务仍用 will_vmem_access。禁止在中断、临界区或持锁时进入，禁止保留指针、跨任务传递指针、递归调用或在函数体内阻塞。关闭运行时之前必须让业务任务退出。
- 异常入口校验任务、mcause 和 mtval，保存寄存器后经 mret 返回业务任务。业务任务通过信号量等待，WCP 服务任务发起迁移。成功后用专用 ecall 装回原寄存器和 mepc，CPU 重试原指令。非目标异常交给 IDF。
- 旧节点先撤权再同步缓存。数据传输期间，单核服务任务仅在关中断的短区间临时打开权限，每次复制至多 256 B。源端复用 4096 B 缓冲区。接收校验与缓存同步完成后等待提交，只有提交或确认回滚才能重新开放。MMU 映射保持固定。
- timeout_ms 约束单次所有权请求，不包含服务任务停顿。迁移失败通过 longjmp 退出函数体，返回错误，已完成的写入不会回滚。禁止依赖 C++ 析构或在函数体内持有待释放资源。作用域期间拒绝释放该对象，但仍可迁移。复合读改写不具备跨节点原子性，应用需自行同步。
- PMA 权限按整区、整核生效，无法隔离同机恶意任务，也无法检查区内越界或失效裸指针。该路径仅适用于可信应用。

### 单板回归

使用已打补丁的 SDK，在仓库根目录构建[单板测试](../tests/pma/main/main.c)。

```sh
b="$HOME/wp-board-idf611-build"
idf.py -C tests/pma -B "$b" -D IDF_TARGET=esp32c61 -D SDKCONFIG="$b/sdkconfig" \
    -D 'SDKCONFIG_DEFAULTS=sdkconfig.defaults' build
```

独立单板配置的原示例基址为 0x42040000；切换 SDK 或固件时须重新核对。历史 ESP32-C61 v1.0 实测四个区域共 16 页。每页首尾字分别触发读、写，64 次精确地址检查和原指令重试通过。另有 4 次超时和 4 次过期引用拒绝，串口结束标记为 `WillOS PMA PASS hits=68`。目录和远端响应由测试替身提供，真实运行异常向量、跨任务阻塞唤醒、PMA、缓存同步及数据读回。无线多板迁移仍需联调。主机 wcp_vmem_group 使用三节点模拟网络，检查完整 256 KiB 对象往返、相邻区域、重新分配清零和代次检查。

当前 v6.1.1 独立补丁版的 PMA+WCODE dual 构建已验证（不是实板运行）：

```sh
b="$HOME/wp-dual-idf611-build"
idf.py -C tests/pma -B "$b" -D IDF_TARGET=esp32c61 -D SDKCONFIG="$b/sdkconfig" \
    -D 'SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.dual' build
```

该次生成 330960 B 固件，ELF 的 _rodata_reserved_end 为 0x4204d2a4，低于 dual 的 0x42080000（向 256 KiB 对齐）示例基址。不能据此推断完整固件、纯 PMA 探针或其他板的实际可用 PSRAM 地址；启动校验和板级复测仍不可省略。详见 [迁移记录](implementation-status.md#2026-12-27-esp-idf-v611-迁移)。

## Linux 缺页实验

wcp_vmem_fault 只在一个模拟节点安装固定应用窗口。memfd 的内核别名供传输使用，应用别名初始 PROT_NONE。使用 MAP_FIXED_NOREPLACE 避免覆盖现有映射。线程访问异常时只通过管道报告地址并等待。服务线程在已知原引用的前提下调用 will_vmem_resolve，校验范围和代次并驱动 WCP。目标在提交后开放访问，旧节点在投票前撤权，只有确认中止或恢复快照才恢复原权限。唤醒后 CPU 重试原指令。

测试覆盖一次线程一次故障、迁出再迁入、持久化失败恢复、私有堆耗尽和离线访问。实验没有为任意多线程安装全局缺页处理器，也不能保护同一页内的越界或旧裸指针。不得把它视为 C61 实机验证。

## 固定作用域与回收

will_vmem_run_pinned 在进入业务回调前取得本地所有权。每实例只允许一个固定作用域，期间拒绝迁出与释放。will_vmem_run 的按需缺页语义保持不变。业务任务退出后再销毁服务。

在 menuconfig 中选择每次临界区复制上限（256、512 或 1024 B）。CONFIG_WILL_PMA_COPY_CHUNK 由该选项生成，默认 256 B。原先直接指定非默认值的配置需要重新选择。迁出直接分段写入 WCP 池。释放后每轮最多擦除 4096 B，完成整页同步前不能重用。保护恢复失败且能确认撤权时隔离该页，无法保证撤权时保留系统故障保护。tests/pma 的双端回环用于验证内存和协议路径，不能测量无线中断延迟。
