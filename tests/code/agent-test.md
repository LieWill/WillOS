# WillOS WCODE Agent 测试说明 · ESP-IDF v6.1.1

> 本文为独立 v6.1.1 SDK 实验的复测流程，当前普通主固件同为 v6.1.1，但不使用实验补丁，见根 README。历史测次编号只用于对照。
>
> 共享异常页实验优先执行 [Trap Page 专项说明](agent-trap.md) 的 T 组。以下 mcause=1 和每轮重新缺页的判据仅适用于原 PMA 配置。

## 交给 Agent 的执行任务

请在当前工作树独立复测 IDF 6.1.1 迁移。只执行测试、收集证据、生成报告，不修改源码和 SDK。按同目录的《WillOS-WCODE-Agent测试输出要求》交付一份 Markdown。优先回答三个问题。

1. 最后一次 Bootloader 配置传递修改是否生效，启动和应用是否使用一致的 PMA 布局？
2. 新版公开 MMU 接口能否在真实取指异常后恢复执行，重启能否沿用已有 Flash 副本？
3. 新版 PSA Crypto 下能否完成认证无线拉取，缺页无源时是否保持零擦写？

执行顺序为 V01、H/P、B、V02 至 V04、R01、R02、R03、R04、C01、C02、恢复双板 radio。C03 和 X 组按资源独立记录。旧版实测和本次迁移中途生成的二进制均不可用于判定通过。若仅获软件测试授权，完成构建和静态检查，板端项标 BLOCKED。

## 任务和边界

在 Ubuntu 24.04 或 WSL 的仓库根目录执行，记录实际工作树和 SDK 状态。禁止 reset、clean、替换分支或把现有测试结果当成本次实测。交付一个自包含的 Markdown 文件，使用配套输出模板。若遇到失败，保留首个失败现场，继续互不依赖的项目。

单板和双板程序都会改写 Flash，代码缓存位于 0x300000 至 0x3FFFFF。仅操作已授权的两块测试板。核对芯片、STA MAC、容量、现有分区归属。不得整片擦除、恢复旧固件或盲用上次 COM 号。未获测试板写入授权或板卡不匹配时只做主机与构建测试。固件未支持加密缓存分区。不要关闭安全启动、Flash 加密或内存保护。不得输出任何密钥、pair.h、完整二进制或原始 Flash。

## 1. 基线和主机

运行下列命令并保留退出码。使用同一 Bash 会话。每次测试使用新目录，防止覆盖此前结果。

```bash
export REPO="$(git rev-parse --show-toplevel)"
cd "$REPO"
set -eo pipefail
export RUN=$(mktemp -d "$HOME/wcode-report.XXXXXX")
export WCODE_BUILD_ROOT="$RUN/build"
export PACK="$RUN/pack"
git rev-parse HEAD
git status --short > "$RUN/status.txt"
git diff --check
uname -a
source ~/esp/esp-idf-v6.1.1/export.sh
idf.py --version
git -C "$IDF_PATH" describe --tags --always --dirty
git -C "$IDF_PATH" rev-parse HEAD
sha256sum firmware/patches/esp-idf-v6.1.1-c61.patch
git -C "$IDF_PATH" apply --reverse --check "$PWD/firmware/patches/esp-idf-v6.1.1-c61.patch"
xtensa-esp-elf-gcc --version
riscv32-esp-elf-gcc --version
cmake -S tests/wcp -B "$RUN/host" -DWCP_SANITIZE=ON
cmake --build "$RUN/host" -j4
ctest --test-dir "$RUN/host" --output-on-failure -j4 | tee "$RUN/ctest.log"
ctest --test-dir "$RUN/host" -R 'wcode_pages|wcp_(wide_)?runtime' --repeat until-fail:20 --output-on-failure
bash tests/wcp/wcode/pack.sh "$PACK"
sha256sum "$PACK"/page-*.bin "$PACK"/pages.c "$PACK"/layout.json
```

V01 要求 v6.1.1 基线、补丁反向只读检查成功、记录两套 GCC 版本。反向检查只使用 --check，严禁实际撤销补丁。使用 v6.1.1 和 firmware/patches/esp-idf-v6.1.1-c61.patch。仅在独立实验 SDK 副本中确认补丁状态；新副本在官方同版本 SDK 根目录用 git apply 应用该补丁一次，安装 esp32c61、esp32s3 工具链。不要叠加 5.5.4 补丁。务必用新目录重新生成 Bootloader、分区表和应用。C61 实验构建需核实 bootloader/CMakeCache.txt 中 WILL_PMA_LAYOUT 为 ON，启动加载器 esp_hw_support 的编译参数含 WILL_BOOT_PMA_LAYOUT=1，应用配置启用 WILL_CODE_FAULT、WILL_CODE_FAULT_TRACE 和 ESP_SYSTEM_MEMPROT_PMP。若不一致请停止刷写。

| ID | 操作和判据 |
|---|---|
| H01 | 全量 CTest 零失败，无 ASan、UBSan 报告。带 RV32 工具链时用例数可能增加，列出实际数量 |
| H02 | 直接运行 $RUN/host/test_pages，输出 PASS。Linux x86-64 首次取指实际触发 SIGSEGV，服务线程建立 RX 映射，函数返回 42。模拟重启无额外 pull |
| H03 | 同一程序包含 10 个写失败位置、数据位翻转、固定页拒绝回收、20 页访问及 6 次替换。区分内存模拟写失败与真实断电 |
| H04 | wcp_runtime 和 wcp_wide_runtime 均通过，旧请求和新页内范围请求均完成 |
| P01 | 样例入口 100 和 200 位于 0x43E00000 和 0x43E10000，重复打包地址和摘要不变 |
| P02 | 将 PACK 中的 manifest.json、entry.o、helper.o 复制到新目录，修改副本使两个 provider 都为 1，再用 pages.py 生成到另一空目录，期望仅一页两个不同入口 |
| P03 | 在另一清单副本删除 entry 的 depends，打包必须非零退出。禁止修改原始 PACK |
| P04 | 在副本保留 layout.json，修改 helper 的乘数并重新编译 helper.o，保持 ABI 和地址，重打包。预期仅第二个镜像摘要变化。若链接布局变化，记录实际差异 |

主机测试的内存后端保留了进程内字节数组。P01 的 sha256sum 对象是未填充传输镜像，目录摘要覆盖补零到 65536 字节的内容。不能直接比较两者。

## 2. 板端构建

Windows 主机上，即使 WSL 没有 ttyACM、CIM 报错，也可以在 Windows PowerShell 使用以下只读枚举。此操作不会打开串口。

```powershell
Set-Location 'C:\path\to\WillOS' # 替换为实际工程目录；Windows Python 需安装 pyserial
python -c "import serial.tools.list_ports as p; print([(x.device,x.hwid) for x in p.comports() if x.vid])"
```

VID:PID 303A:1001 可用于筛选候选设备。USB 序列号可与历史记录交叉比对。烧录前仍要按第 3 节核验设备。仅做 B01/B02 交叉编译时，若设备不在线，可用明确注明为虚构占位的 MAC 生成独立构建用配对文件，在报告中注明地址来源。占位配置不得用于实板。不得将编译通过算作无线测试通过。

H03 还包含两组独立冷热扫描。首个页面分别访问 1 次和 2 次，逐次释放，再顺序访问其余 19 页。重新打开后离线检查首个页面，预期 retained 为 0、1，均有 20 次模拟代码槽擦除和 6 次淘汰。这只覆盖 X05 的单节点算法部分。


确认 PACK 为本次生成且路径不含空格。使用读取到的 Wi-Fi STA 地址替换下方两个示例值。pair.py 仅运行一次，两个工程共享同一个私密头文件。每次重新配对使用新的 PACK。构建脚本使用WCODE_BUILD_ROOT 下按芯片与模式隔离的目录。未指定根目录时沿用用户主目录。已有缓存自动复用其生成器。若指定 WCODE_GENERATOR 与缓存冲突，请换新的根目录，重复构建会更新构建产物。

```bash
: "${C61_MAC:?Set verified C61 STA MAC}" "${S3_MAC:?Set verified S3 STA MAC}"
python3 tests/code/pair.py "$PACK" "$C61_MAC" "$S3_MAC"
bash tests/code/build.sh esp32c61 radio
bash tests/code/build.sh esp32s3 radio
bash tests/code/build.sh esp32c61 probe
bash tests/code/build.sh esp32c61 miss
for b in "$WCODE_BUILD_ROOT"/will-code-{esp32c61-radio,esp32s3-radio,esp32c61-probe,esp32c61-miss}; do
  sha256sum "$b/will_code_probe.bin" "$b/partition_table/partition-table.bin"
  grep -E 'CONFIG_(IDF_TARGET=|MMU_PAGE_SIZE=|WILL_CODE_FAULT=|WILL_PMA_WINDOW=|PARTITION_TABLE_CUSTOM=|SPIRAM=)' "$b/sdkconfig"
done
```

B01、B02、B03 分别记录三次构建。确认 C61 代码配置开启、数据 PMA 关闭、页大小 65536。S3 无 RV32 执行路径。若出现 SDK 符号缺失，先核对 SDK 和补丁。记录实际命令、链接错误和构建目录，不通过关闭保护绕过。

### 2.1 新版本刷写前检查

复测 0110 报告时，按数值验证页大小，0x10000 和 65536 均为 64 KiB。三套 C61 均须完整执行检查并记录退出码。缺项、重复、无法解析或数值不符均停止刷写。保留上次字符串匹配失败的记录。若 R01 因已有缓存未能实测冷加载，可继续独立验证 R02、R03 和 C01，R04 仍要求先确认 R02。

B04 为 C61 miss 构建。以下命令在仓库根目录执行。保持 set -eo pipefail，任何失败均需记录具体目录和首条错误。V01 至 V04 未通过时禁止刷写相关固件。可以在新会话继续独立的主机项目。

```bash
cd "$REPO"
for mode in radio probe miss; do
  b="$WCODE_BUILD_ROOT/will-code-esp32c61-$mode"
  echo "$b"
  grep -E '^WILL_PMA_LAYOUT:[^=]+=ON$' "$b/bootloader/CMakeCache.txt"
  python3 - "$b/bootloader/compile_commands.json" <<'PYBOOT'
import json,sys
rows=[r for r in json.load(open(sys.argv[1])) if r["file"].endswith("/esp32c61/cpu_region_protect.c")]
assert rows, "missing C61 bootloader protection compile command"
for r in rows:
    cmd=r.get("command") or " ".join(r["arguments"])
    assert "-DWILL_BOOT_PMA_LAYOUT=1" in cmd, "bootloader PMA layout absent"
    print(r["file"], "WILL_BOOT_PMA_LAYOUT=1")
PYBOOT
  for key in WILL_CODE_FAULT WILL_CODE_FAULT_TRACE ESP_SYSTEM_MEMPROT ESP_SYSTEM_MEMPROT_PMP; do
    grep -Fx "CONFIG_$key=y" "$b/sdkconfig"
  done
  python3 - "$b/sdkconfig" <<'PYMMU'
import sys
from pathlib import Path
key = "CONFIG_MMU_PAGE_SIZE="
values = [line[len(key):].strip() for line in Path(sys.argv[1]).read_text().splitlines()
          if line.startswith(key)]
if len(values) != 1:
    sys.exit(f"{sys.argv[1]}: missing or duplicate {key} {values}")
raw = values[0]
size = int(raw, 0)
print(f"{sys.argv[1]}: {key}{raw} ({size} bytes)")
if size != 65536:
    sys.exit("WCODE requires 65536-byte MMU pages")
PYMMU
  if grep -Fxq CONFIG_WILL_PMA_WINDOW=y "$b/sdkconfig"; then exit 1; fi
  riscv32-esp-elf-nm -n "$b/will_code_probe.elf" > "$b/symbols.txt"
  for sym in __wrap_xt_unhandled_exception esp_mmu_map_virt esp_mmu_unmap; do
    grep -E " [Tt] $sym$" "$b/symbols.txt"
  done
done
s3="$WCODE_BUILD_ROOT/will-code-esp32s3-radio"
if grep -Eq '^CONFIG_WILL_(CODE_FAULT|PMA_WINDOW)=y' "$s3/sdkconfig"; then exit 1; fi
for b in "$WCODE_BUILD_ROOT"/will-code-*; do
  echo "$b"
  sha256sum "$b/bootloader/bootloader.bin" "$b/will_code_probe.elf"
  python3 "$IDF_PATH/components/partition_table/gen_esp32part.py" "$b/partition_table/partition-table.bin"
  cat "$b/flash_args"
done
```

| ID | 通过条件 |
|---|---|
| V02 | 三套 C61 Bootloader 缓存及实际编译命令均满足上述条件。仅有应用配置不能判 PASS |
| V03 | 三套 C61 应用保护开关、64 KiB 页和 ELF 符号齐全。S3 未启用 RV32 取指或数据 PMA。静态检查不能代替异常恢复实测 |
| V04 | 四套构建均有匹配的 Bootloader、分区表和应用。核对 factory 从 0x10000 开始、容量 0x200000，will_code 从 0x300000 开始、大小 0x100000。按 flash_args 的实际偏移、文件长度和擦除扇区核算，禁止覆盖 NVS 或代码缓存 |

若已有 v5.5.4 的有效缓存，优先保留首次切换 SDK 的串口日志。只有旧页摘要、布局及缓存来源均可证明一致，且新版首次 cache_only 成功、无拉取时，才可报告跨版本复用。否则单独说明证据不足。不要先刷 probe。

## 3. 实机验收

优先双板冷启动，单板程序可能已把第二页写入 Flash。若缓存已命中，记录为暖启动，不能判定无线冷加载成功。可以用 P04 的独立测试镜像使第二页变更，此时计算结果需随样本修改，必须同步调整测试断言并记录差异。未获单独授权不得擦除缓存来制造冷启动。

使用 esptool 的 chip_id、read_mac 和 flash_id 核对端口。Linux 串口已转发时，在各自构建目录执行以下命令，将 PORT 替换为核对后的设备路径。Windows 占用串口时，在 Windows Python 环境用同一构建目录的 flash_args 和对应相对文件执行，使用匹配的 esptool 版本。一次只允许一个程序打开同一串口。

```bash
cd "$WCODE_BUILD_ROOT"/will-code-esp32s3-radio
python -m esptool --chip esp32s3 -p "$PORT_S3" -b 460800 write-flash @flash_args
cd "$WCODE_BUILD_ROOT"/will-code-esp32c61-radio
python -m esptool --chip esp32c61 -p "$PORT_C61" -b 460800 write-flash @flash_args
cd "$REPO"
```

115200 波特率同时记录两个 USB Serial/JTAG 端口。先启动 S3，再复位 C61；串口重新枚举后重新核对身份。单次等待 45 秒，连续三次复位无进展或发生 panic 就停止该项，保存完整首轮日志、寄存器、回溯和 ELF 摘要。禁止在重启循环中连续刷写。

| ID | 操作 | 必要证据 |
|---|---|---|
| R01 | 双板无线冷启动 | 两端 active，C61 本地缓存缺失，source,node=2 且 status=0，两个目标 PC 均产生 mcause=1，10 次 value=43，最终 WCODE radio PASS |
| R02 | 双板保持通电，仅硬复位 C61 | cache_only,status=0,value=43，无 source 行，source_bytes=0，10 次返回正确 |
| R03 | 关闭 S3，重新启动 C61 | 同 R02，允许没有 active 行。离线命中不能依赖对端 |
| R04 | 在确认缺失第二页且 S3 离线时启动 | 缓存缺失被拒绝，无错误成功结果，无无穷缺页或看门狗复位。若无法制造该条件填 NOT_RUN |
| C01 | 单板 probe | 在 "$WCODE_BUILD_ROOT"/will-code-esp32c61-probe 使用对应 flash_args。两次 status=0、result=43，faults 依次为 2 和 4，最终 WCODE PASS |
| C02 | 单板重启 | 首次重新校验两页，无 source page 行，downloads=0。重复执行时允许重新映射 |
| C03 | 比较两个 C61 的相同入口 PC | 需要第二块 C61。只有 C61 和 S3 时填 BLOCKED |

若先运行单板定位硬件问题，再运行无线实验，需要保留缓存前置状态。所有测试结束后将双板 radio 作为最终测试固件，禁止恢复原始 Flash。若固件会反复崩溃，停止该板运行并报告。

## 4. R04 离线缺页专项

先完成 R02，确认第一页已缓存。保持同一份 PACK，运行以下命令。此固件不包含任何可执行页源。

```bash
cd "$REPO"
cd "$WCODE_BUILD_ROOT/will-code-esp32c61-miss"
```

仅在已核对目标并获准刷写时，用本目录 flash_args 写入 C61。程序不启动无线，仅在 RAM 目录改变第二页布局标识，使其已有副本失效。预期两次进入第一页、随后在第二页收到 WILL_ERR_OFFLINE，串口两次出现 page=2,status=3、erases=0、writes=0，末尾 WCODE offline miss PASS。若 page=1，先核实前置缓存。恢复 radio 固件并复位，要求 cache_only 返回 43。注明这是逻辑缺页和禁用代码源实验，不能代替物理断电、实际失联超时或掉电注入。不得擦除缓存。

R03 需要物理断开 S3 供电，保留 C61 串口日志。X01 需要可控断电设备和带写入阶段标记的专用固件。当前不能精确切断写入阶段时记 BLOCKED，避免用随机拔线代替。

## 5. 扩展验证与限制

X01 为真实掉电时序注入，X02 为并发同页请求合并，X03 为 256 KiB WDSM 与代码联合负载，X04 为 30 分钟稳定性，X05 为多节点热点与扫描替换对比，X06 为远程线程入口及错误传播。当前工程没有自动完成这些场景。缺少设备或实现填 BLOCKED，未执行填 NOT_RUN。不得用主机模拟结果代替。

性能记录按冷启动、重启首次、连续调用分别统计。radio 的 us 包含异常诊断输出；source_bytes 同时包括内置源和远端源，实际下载量按成功的 source,node=2 的 n 累加。faults 统计进入映射流程次数，真实异常次数按 code_fault 行计数。每组记录 n、P50、P95、P99、最大值。少于 100 次的 P99 必须标注样本不足。不得从单次样本外推吞吐率、Flash 寿命或长期可靠性。


## 6. 迁移专项结论

- H05 单独记录 test_pages 中 17017 字节、3000 字节拉取上限、7 次拉取和 8 次整页数据写入断言。先确认断言已启用，再引用进程退出码。8 次为模拟后端 API 调用，不能推断物理编程次数。
- R01 若只命中暖缓存，明确标为 NOT_RUN。只有成功的远端 source 行和对应结果才证明本轮实际走过无线拉取。保留两板的启动版本、第一条错误及第一次恢复记录。
- 对照两个取指 PC、mcause、mtval 和返回值。若发生异常，使用对应构建的 ELF 与 riscv32-esp-elf-addr2line -pfiaC -e 解码固件地址。固定窗口中的页地址按 layout.json 解释。
- 最后记录两块板所留固件、是否改写过缓存、是否发生恢复失败和仍待验证的项目。不要将历史 342 微秒作为硬性通过线。
