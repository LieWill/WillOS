# WillOS WCODE 共享异常页实验与测试交付

这是独立 ESP-IDF v6.1.1 共享异常页实验规程；在 Ubuntu 24.04 或 WSL 的仓库根目录运行并记录实际版本。执行者只测试和记录，勿改 SDK 或源码。按同目录 agent-test.md 的设备身份、烧录范围、密钥和日志要求操作。沿用 agent-output.md 的报告格式，增加本文 T 组。旧版 mcause=1 的结果仅供 PMA 对照。没有真板证据的测试保留 BLOCKED 或 NOT_RUN。

## 构建和刷写边界

先执行 agent-test.md 中 V01、主机测试和重新打包步骤，保留 RUN、PACK、WCODE_BUILD_ROOT。需使用含共享页补丁的本地 ESP-IDF 6.1.1。反向检查仅用 --check。确认主机 wcode_pages 输出包含 warm scope pins 14 pages。使用新建构建目录。

```bash
export REPO="$(git rev-parse --show-toplevel)"
cd "$REPO"
set -eo pipefail
(cd "$PACK" && sha256sum --check trap.sha256)
for m in trap trap-sweep; do
  bash tests/code/build.sh esp32c61 "$m" | tee "$RUN/$m.log"
  b="$WCODE_BUILD_ROOT/will-code-esp32c61-$m"
  grep -Fx CONFIG_WILL_CODE_TRAP=y "$b/sdkconfig"
  grep -Fx CONFIG_WILL_CODE_TRAP_PROBE=y "$b/sdkconfig"
  python3 "$IDF_PATH/components/partition_table/gen_esp32part.py" "$b/partition_table/partition-table.bin"
  sha256sum "$b/will_code_probe.bin" "$b/partition_table/partition-table.bin"
done
grep -Fx CONFIG_WILL_CODE_TRAP_SWEEP=y "$b/sdkconfig"
```

逐个检查原 V03/V04 的启动配置、PMP、页大小、分区及 flash_args。仅 C61 的新增 will_trap 必须是 data/0x41、0x2f0000、0x10000。首次启动会自动将此区域的非零内容擦写成全零，之后只读校验。确认原设备该区域可用后再刷。will_code 仍为 0x300000 至 0x3fffff。禁止整片擦除、清空缓存来制造冷启动、输出 pair.h 或密钥。不要混用旧分区表。使用每个目标自带的 flash_args。若条件不符，停止刷写并保留构建证据。

## 首轮 C61 单板

先刷 trap，保存从复位开始的完整串口日志。T01 至 T04 通过后刷 trap-sweep。遇到 panic 保存寄存器、回溯、ELF 地址解析及最后成功页，停止同一故障的重复刷写。

| 编号 | 判据 |
|---|---|
| T01 | WCODE init=0。初始化已回读 32 个映射，物理地址均为 0x2f0000。逐条保存并比对 alias 日志的 index、va、pa、target 和分区表 |
| T02a | trap 依次测试 32 页的 0、2、0x120、0x8002、0xfffc、0xfffe，逐行比对 mcause=2 及 mepc=0x43e00000+页号×65536+偏移，最后 TRAP aliases=32 probes=192 PASS。mtval 只记录 |
| T03 | 探针之后，真实执行入口及 helper 各触发一次异常，PC 与 layout.json 一致。run=0 status=0 result=43 faults=2。记录 downloads 和 flash，区分本地已有副本与新装载 |
| T04 | run=10000 仍为 status=0 result=43 faults=2，并出现 WCODE PASS。两条 run 日志之间没有 code_fault，下载与 Flash 命中计数不变 |
| T02b | trap-sweep 每页 32768 个对齐地址，逐次由固件核对原 PC 和异常号。完整 32 个页汇总、TRAP aliases=32 probes=1048576 PASS、随后 T03 和 T04 再通过。逐页记录耗时，只打印页首和异常 PC 差异。缺少全扫证据不能宣称全覆盖 |

探针主动离开异常现场，不装载代码。T03 才走保存寄存器、重映射、原 PC 重试。faults 计数只统计真实装载路径，必须同时核对串口异常日志。两个样例页不能证明实际同时常驻 14 页。

## 0136 复测顺序

原报告已完成 T01 至 T04，本轮优先用 trap 补录 32 条 alias 日志，然后 T06、T07、T05。除非修改了探针或异常路径，全扫可以引用 0136 结果并注明未重跑。使用不同构建目录，勿复用旧 S3 分区表。

### T06 单板独立验证

用标准两页 PACK 构建 C61 trap 和 trap-miss。先运行 trap，确认两页执行成功。刷 trap-miss 后检查连续两次 page=2、OFFLINE、flash=1、erases=0、writes=0。再刷 trap，确认 result=43、downloads=0、flash=2。此项不依赖 S3 或双板预热。

### T07 真板边界

此阶段使用独立测试目录，正常的缓存安装与淘汰会替换 C61 上的旧样例副本，禁止手工擦除。先完成 T06 并保存日志。若需要保留原缓存内容，跳过 T07 并注明原因。

```bash
python3 tests/code/chain_pack.py "$RUN/chain"
PACK="$RUN/chain" bash tests/code/build.sh esp32c61 trap-chain
PACK="$RUN/chain" bash tests/code/build.sh esp32c61 trap-illegal
grep -Fx CONFIG_ESP_SYSTEM_PANIC_PRINT_HALT=y "$WCODE_BUILD_ROOT/will-code-esp32c61-trap-illegal/sdkconfig"
```

- T07a 刷 trap-chain。前两次 14 层非尾调用都返回 14，累计 faults=14、14。第三次尝试第 15 层须返回 WILL_ERR_NO_SPACE，输出保持 UINT32_MAX。该次实际发生一次未装载异常，统计 faults 仍为 14。
- T07b 退出后单独调用第 15 页，返回 1，faults=15，evictions 比上一步增加 1。再调用原 14 层链返回 14，faults=29，出现 T07 chain PASS。核对异常地址、替换前后计数和返回值。
- T07c 最后单独刷 trap-illegal。先确认第 15 页普通调用返回 1，再由同一入口跳到已映射页内的全零指令。仅本用例预期一次系统 Illegal instruction 停机。要求异常 PC 等于打印的 expected illegal pc 和 chain/layout.json 中 99 的入口，mcause=2，不能被分页器接管、返回或无限重试。保存现场后切换下载模式刷下一固件。其余 panic 一律按失败处理。

### T05 无线与恢复

恢复原标准两页 PACK，按 agent-test.md 配对。构建 esp32s3 radio、esp32c61 trap-radio。S3 使用 sdkconfig.provider 和 partitions-s3.csv，仅提供 RV32 数据。解析 S3 新表确认没有 will_trap，所有分区、flash_args 及擦除扇区均避开 [0x2f0000,0x300000)。该区已有未知内容，不擦写、不迁移、不输出原始内容。用 esptool 在刷前与运行后分别只读这 65536 字节，比较 SHA-256。保留一致性结论。S3 无需该区全 FF 或全零。若地址有冲突或摘要不同立即停止。

先启动 S3，再运行 C61 trap-radio。T07 已自然更换目录时，无需清缓存即可尝试无线冷加载。要求 cache_only 离线、双方 active、C61 记录 source,node=2 的成功拉取、结果 43、后续热调用无新增异常。单独记录重启后 cache_only 成功且无下载。已有副本时无线冷加载标 BLOCKED，不影响重启验证。最终保留 C61 trap-radio 与 S3 radio。

报告保存到仓库外的实验记录目录，建议文件名 WillOS-WCODE-测试结果-YYYYMMDD-HHmm.md。附 T01 至 T07 状态、命令及退出码、固件哈希、板卡身份、日志路径、实际及预期的异常次数、首个错误 PC、结果和缓存计数。报告应独立可复核，不以单行 PASS 代替数据。

## 本次增量验收 T08 至 T11

沿用上述测试环境和保密要求。先构建所有镜像，T08 紧跟 T07b，T09 在 T05 无线冷加载之前。最终运行 T10 和 T11。历史 T08–T11 测次的主机基线为 82 项（该测次删除 9 项旧租约测试并新增 wcp_first_alloc）；本次复测应以 CTest -N 列出的实际用例数为分母，不沿用历史数量。

### T08 执行期间替换与返回取指

trap-chain 已包含固定与可替换两组。从不同目录切入，T07b 对比进入第 15 页前和返回 14 层链后，累计淘汰增量应为 2，回到原链只增加 1。映射缺页次数与 Flash 安装次数分开报告。

在 T07 chain PASS 和 T08 return PASS 之间保留所有 code_fault 行。第一条应为 0x43ee0000，后续至少出现一次前 14 页内的返回 PC，mcause=2。用下列命令反汇编实际产物，核对每个返回 PC 恰好是相应 jalr 后第一条指令。本次构建偏移为 0x14。记录 status=0、value=15、faults 和 evictions 的增量，均至少为 2。若仅看到入口缺页或调用从头重放，判 FAIL。T07c 保存至系统停机末行。

```bash
for n in $(seq 1 14); do
  riscv32-esp-elf-objdump -D -b binary -m riscv:rv32 "$RUN/chain/page-$n.bin"
done
```

### T09 同一 C61 同一任务中的取指及数据异常

```bash
b="$RUN/dual-1201-recheck"
idf.py -C tests/pma -B "$b" -DIDF_TARGET=esp32c61 -DSDKCONFIG="$RUN/dual-1201-recheck.config" \
  '-DSDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.dual' build
grep -E '^CONFIG_WILL_(PMA_WINDOW|CODE_FAULT|CODE_TRAP|PSRAM_BASE)=' "$RUN/dual-1201-recheck.config"
riscv32-esp-elf-nm "$b/will_pma_test.elf" | grep -E '__wrap_xt_unhandled_exception|will_data_exception|will_code_wait|will_fault_wait'
python3 "$IDF_PATH/components/partition_table/gen_esp32part.py" "$b/partition_table/partition-table.bin"
```

1201 复测必须使用全新构建目录和配置文件。确认 CONFIG_WILL_PSRAM_BASE=0x42080000。检查 map 中 _rodata_reserved_end 不大于该值，四个区域合计 1 MiB。若出现 PMA FAIL window unavailable，保存布局行和 will_mmu 日志，判 FAIL。禁止绕过校验或降级保护。

检查只有一个异常入口，三个开关均为 y。核对分区和 flash_args 后按原流程刷 C61。首个 code_fault PC 应为 0x43e00000。保存四区结果、T09 dual PASS code=1 data=68 和 WillOS PMA PASS hits=68。68 含 64 次有效数据异常及 4 次预期超时。过期引用再拒绝 4 次。PSRAM 地址不符时记录实际地址，停止该用例，不能关闭保护取得通过。目录和对端由测试替身提供，单板结果不计双 C61 无线通过。

### T10 真实离线和掉电

完成 T05 冷加载并核对结果 43。人工断开 S3 所有供电，记录断电时间和串口消失。保持 S3 离线，彻底切断 C61 供电约 5 秒再连接，只接 C61。核对新启动日志、cache_only 成功、value=43、flash=2、source_bytes=0。记录恢复时间、物理操作和双方串口证据。复位键或软件禁用源不能替代。此项只验证已提交副本掉电恢复，写入中断另列 NOT_RUN。不要对不确定的供电连接操作。

### T11 人工监看 30 分钟

T10 重启后直接沿用 trap-radio，见首条 soak 后恢复 S3，核对 WCODE active。保持 C61 连续运行，期间无需持续断电。每 30 秒记录 calls、heap、largest 和 stack。最终必须有 soak PASS 且 us 至少 1800000000。记录起止、最低值、前后 5 分钟空闲堆趋势和中断次数。重启、死锁、错误结果、意外缺页、再次下载、额外槽擦除或持续内存下降均判失败。仅覆盖热执行和无线会话，不外推到 24 小时或连续无线下载。

报告沿用 agent-output.md，逐项列出 T07b、T08、T09、T10、T11 的预期、实测和证据。人工操作无法完成时标 BLOCKED，不能用软件模拟填 PASS。
