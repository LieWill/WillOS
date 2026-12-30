# ESP32-C61 默认 16 KiB WCODE 与 Provider 原始 Flash XIP

## 布局与边界

在 ESP-IDF v6.1.1、ESP32-C61-N8R2 上，SDK 默认根据 8 MiB Flash 选择 64 KiB MMU 页。可选的 16 KiB profile 不虚报物理 Flash 容量，而由独立 Kconfig patch 选择真实 16 KiB。硬件实际寄存器/SDK HAL 可读回 16384；C61 有 512 个 MMU 表项及 512 个可寻址物理页，故 Flash 和 PSRAM 共用虚址区间为 `0x42000000 .. 0x427fffff`（8 MiB），物理单一目标可寻址 8 MiB。链接器 `IDRAM0_2_SEG_SIZE=(CONFIG_MMU_PAGE_SIZE << 8)` 则给普通静态链接段 4 MiB，并非 MMU 的全部 512 项。实际两块板都能映射 Flash 最后物理页 `0x7fc000`，读取与 flash read 完全一致；2 MiB PSRAM 仍可用。

| 项目 | 64 KiB 回退 | 16 KiB 默认 |
|---|---:|---:|
| 全局代码 VA | 0x43e00000 | 0x42780000 |
| manifest 最大虚拟页数 | 32 | 32 |
| 逻辑代码窗口 | 2 MiB | 512 KiB |
| 持久缓存分区 | will_code | will_code16 |
| 数据槽位 / 单次保留备用槽 | 15 / 1 | 60 / 1 |
| 索引总保留空间 | 64 KiB | 64 KiB |
| CRC-last 索引记录周转 | 16 × 4 KiB | 8 × 8 KiB |

16 KiB cache 使用不同 magic，保留原 64 KiB cache 不做混用/自动重格式化。60 个数据槽合计 960 KiB，当前 manifest 仍最多 32 逻辑页面；较小页降低单页冷加载而不是增加任意大小函数的上限。固定 VA 窗口必须同时不与项目静态链接、PSRAM 及动态映射冲突。WDSM 普通 4 KiB 对象页和软件驻留段不变化。当前默认是下文的共享保护页硬件异常（真实 illegal-instruction fault）；受控显式 acquire/map 可作为回退。PMA 硬件重映射及无共享保护页的 instruction-access fault 仍不兼容，CMake 拒绝。不能把显式调用测试误称为透明缺页。

## 可选：显式映射/软件桩回退（16 KiB MMU 仍真实开启）

1. 在用于本项目的 ESP-IDF v6.1.1 **独立工作副本**应用 `firmware/patches/esp-idf-v6.1.1-c61-mmu16.patch`，原 SDK 的 64 KiB 默认不变。
2. 使用全新的 sdkconfig/build 路径，例如在 firmware 目录：
   ```sh
   idf.py -B build-mmu16 -D SDKCONFIG=build-mmu16/sdkconfig \
     -D "SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.mmu16" build
   ```
   核对生成配置 `CONFIG_MMU_PAGE_SIZE=0x4000`、`CONFIG_ESPTOOLPY_FLASHSIZE="8MB"`。生产 profile 启用 WCP/cluster，其新增分区 `will_code16` 处于 0x400000–0x4fffff，原分区一律保持其地址不变。首次在已有设备上启用前：备份，核对该区域实际未分配/未存储用户数据，再决定是否更新分区表；禁止直接整片擦除。
3. 现有 v6.1.1 bootloader 可从 App descriptor 的 `mmu_page_size` 重设硬件页粒度；实际验证由之前 64 KiB bootloader 原地启动16 KiB App，未改 bootloader。若其他 bootloader 未验证兼容，不应盲刷。
4. 恢复时采用原 64 KiB SDK profile、原 64 KiB pack manifest/镜像及原 will_code 分区；不得混用不同几何的 manifest 或在正在执行时切换 MMU。16 KiB 多节点统一部署，混合几何/不同 VA 的跨节点代码镜像不受支持。

## 打包与 Provider 直映

```sh
python3 tools/willpack/pages.py spec.json out16 --page-size 16384 --provider-c 2
```

`pages.c` 是全节点同版 manifest；`provider-2.c` 只进 Provider 2 的 App，含本节点独有、专用且 16 KiB 对齐的完整 Flash RO 页，链接内容、零填充、页尾保护和包 digest 一致。Requester 不编入该原始定义。生成物包含 `will_provider_images` / `will_provider_image_count`，可传入 `will_runtime_config_t.images` / `image_count` 供正常 WCP 对端下载，仅 wire 字节上传。只编入 checksum publication marker (`trap.sha256`) 指定的同版文件。不同页几何使用不同输出目录。

应用显式加载路径使用：

```c
// Provider only: #include "provider-2.h" (generated declarations)
will_port_store_t store;
will_code_backend_t backend;
if (!will_wcode_flash_explicit_backend(&store, &backend, 3)) {
    /* unsupported config / missing cache partition: fail without writing */
}
will_code_space_t *space = will_wcode_open(&will_pages, backend);
/* Provider only; generated function verifies local provider identity. */
will_status_t rc = will_provider_register_local(space, local_id);
/* On failure close the space (no registered page is executed). */
/* Resolve entry and dependency pages, then acquire all needed pins before
   calling the resolved RV32 function. Release each pin after execution. */
```

`will_wcode_register_local_image()` 仅接受本 node 的已验证 manifest 身份（ID、provider、version、ABI、地址、长度、build ID、SHA、layout），完整专用页、正确物理页对齐、连续映射到当前 App 的真实 Flash RO 段；拒绝 RAM/PSRAM 指针、错位、错版本和非零尾部。映射时用同一 `will_wcode_acquire_page()`/释放接口及本地 pin/close/evict/unmap 管理，不移动/覆盖原 App 的别名。没有注册本地源的普通注册 blob 仍走原 cache / pull。局部快速路径不调用 WCP 拉取、不擦写代码缓存、不提交索引；open 仍可读取现有索引。原始页必须在注册生命周期保持不可变，禁止不协调的并行 OTA 或直接 Flash 写入；加密 App、Flash 映射不支持的目标，或非专用全页源，不应强制直映。需要普通路径时不注册该源。跨页面依赖必须先显式 acquire/pin，两页一起执行。

## 双板实测（2026-12-29）

ESP-IDF v6.1.1 + 本地 b0cd253 基线（保留未提交 piggyback，默认关）+ 本方案；两板固定 24 Mbps，真实 WCP secure compact。对照此前64 KiB 是不同轮次环境，并非配对A/B。Requester 的 16380 字节 wire 载荷含真实链接 RV32 指令，Flash 全页填零后经 SHA 回读。采样小规模、仅用于功能和初步性能，非稳定尾延时估计。

- 硬件寄存器两板实际 16384，512 项，2 MiB PSRAM，最后物理 Flash 页 0x7fc000 回读匹配。
- Provider 三个原始 App 页实际物理地址 0x2c000 / 0x28000 / 0x24000，别名 0x42780000 / 0x42784000 / 0x42788000。32 组参数及跨页调用计算正确，4 次映射（包括卸载重映）和 1 次热命中，下载/无线请求/写/擦/索引提交全部 0。整个测试含注册、验证、执行、日志和引用生命周期负测约 10.693 ms，不是单次函数延迟。
- Requester 三次真实冷加载均完成 3 个 RPC，冷加载 124.305 ms 平均（123.787–124.673 ms），重开 9.409 ms；每轮 1000 次热命中执行平均 10.79 µs/次。跨页依赖两个额外页面冷下载和持久重开均验证32组参数/返回值。两方向共16次4KiB WDSM迁移均通过，平均约36.14 ms。两端实际回调全部24 Mbps、MAC failed=0。
- 历史64 KiB固定24 Mbps全冷加载基线约480.742 ms（9 RPC）；不同轮次，仅单页大小吞吐方向对比，不能将单个16 KiB页时延直接当成64 KiB分发时延。16 KiB传输 64 KiB 工作集若需四页，将增加独立索引提交与总 RPC 次数。
- 第一次实机负测发现 close 漏检查 local pin，已修复；16/64 KiB宿主ASan/UBSan负例、pin及缓存回归通过，第二次仅Provider App必要纠正，最终双板 PASS。初次和纠正后独立记录完整保留。测试使用事先全FF且实际分区未占用的 0x600000–0x6fffff 临时空间，并非生产部署分区位置。Provider 1 MiB 临时空间回读完全未变；Requester 共修改34个4KiB扇区（14索引/20数据），原 bootloader/分区表/will_code/PHY 均逐字节不变。未自动重刷或自动RUN。


## 默认：16 KiB 共享保护页按需取指

使用 `tools/prepare-c61-sdk.sh <已有ESP-IDF-v6.1.1> <新的SDK目录>` 自动复制并核验；也可在独立 6.1.1 SDK 上依次应用 `esp-idf-v6.1.1-c61.patch`、`esp-idf-v6.1.1-c61-mmu16.patch`、新增的 `esp-idf-v6.1.1-c61-trap16.patch`（不重复应用已安装补丁；在独立 SDK 副本中 `git apply --check`）。source 新 SDK 的 export.sh，在 firmware 下为新 build/sdkconfig 使用默认命令：

```sh
idf.py -B build-mmu16-trap -D SDKCONFIG=build-mmu16-trap/sdkconfig build
```

核对 `CONFIG_MMU_PAGE_SIZE=0x4000`、`CONFIG_WILL_CODE_FAULT=y`、`CONFIG_WILL_CODE_TRAP=y`、两项 PMA 关闭。生产 profile 仅额外保留 `will_trap16`（0x2ec000，16 KiB）；原 `will_trap`（0x2f0000，64 KiB）及 64 KiB、16 KiB 代码缓存分区地址均不改变。启用前必须备份并核实新区域未存用户数据；既有设备的分区升级须明示，不整片擦除。不需要 guard 时显式追加 `sdkconfig.mmu16`；64 KiB 回退追加 `sdkconfig.wcode64trap` 或 `sdkconfig.wcode64`。各模式使用独立 build/sdkconfig，64 KiB 打包加 `--page-size 65536`，不可复用 16 KiB 布局/索引。WDSM 软件页 4 KiB × 256 和 PHY 不改。

SDK 保留 0x42780000..0x427fffff（32×16 KiB）作为受控取指窗口；普通自动映射不得占用它。共享 RX 的物理重叠例外仅适用于该几何的专用全零页，PMP 仅增加对应窗口的 RX 权限。异常处理器只接受当前已注册 worker 在该窗口内的 trap alias、合法 PC 与上下文；保存现场、切换到任务 trampoline，真实数据由独立 owner 拉取，而后 SHA 校验及 RX 映射、恢复原 PC/SP。页号按实际尺寸计算。32 个可执行页最多同时固定 32 页（64 KiB 仍保留 14 页上限）。未映射的页以真实 `mcause=2` 触发非法指令，而不是 PMA `mcause=1`；真实代码页内非法指令不可由共享保护页机制重跑。不要混用显式 loader、PMA 或任意异常恢复。

2026-12-30 双 ESP32-C61（默认切换前的隔离实测）：基线 3741acb 加本适配，两板实际 MMU 寄存器 16384、512 项/512 物理页、2 MiB PSRAM；最高物理页 0x7fc000 独立只读映射检查通过。在 HT20 72.2 Mbps 同一工作负载下，远端 pthread 跨页入口 0x42780000 / 子函数 0x42784000 各触发 `mcause=2`，原 PC/SP 恢复、栈哨兵和返回 128 B 正确。两次热调用未新增异常或无线拉页；第三页注入单字节错误拒绝执行，单独新建任务通过并返回标量 42。每次无线拉取均在 worker 非 ISR 上运行，owner 继续推进。冷 create→join 273.747 ms；两次热调用 36.077/35.847 ms。前一轮 64 KiB 同样短有效载荷（222+20 B）的冷调用为 676.588 ms；这是单轮非统计性对照，不是传输完整 32/128 KiB 数据的吞吐结果。

两轮 Flash 内容独立保护与代码哈希核对均在临时、事前全 FF 未分配区域进行；本测试没有修改生产分区表。除真实 16 KiB 的共享保护页路径之外，未声称验证 16 KiB PMA、任意任务的异常恢复、多页长期压力或物理断线时的完整恢复。217 项 ASan/UBSan 主机回归与两套独立无探针正式 trap 固件构建均通过。
