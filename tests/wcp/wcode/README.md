# WCODE 目录测试

主机的 `wcode_catalog` 测试编译两个 ELF 对象，由 willpack 生成目录后验证依赖闭包。也可用 C61 工具链生成同一结构的目标样本。

```bash
. ~/esp/esp-idf-v6.1.1/export.sh
mkdir -p ~/will-wcode-samples
cp tests/wcp/wcode/manifest.json ~/will-wcode-samples/
riscv32-esp-elf-gcc -c -Os -fno-pic -mno-relax -mabi=ilp32 -march=rv32imac_zicsr_zifencei -o ~/will-wcode-samples/entry.o tests/wcp/wcode/entry.c
riscv32-esp-elf-gcc -c -Os -fno-pic -mno-relax -mabi=ilp32 -march=rv32imac_zicsr_zifencei -o ~/will-wcode-samples/helper.o tests/wcp/wcode/helper.c
python3 tools/willpack/catalog.py ~/will-wcode-samples/manifest.json ~/will-wcode-samples/catalog.c
riscv32-esp-elf-readelf -h -r ~/will-wcode-samples/entry.o
```

生成的 catalog.c 描述入口 100 和依赖 200。缺少 helper 的依赖声明时，工具应报未声明的未定义符号。该例程用于查询与解析验证。

激活 ESP-IDF 工具链后，在主机测试构建目录重新运行 CMake，CTest 会加入 `wcode_elf`。测试验证真实 C61 对象的调用重定位，包含摘要错误、符号越界、未知重定位和失败清理。另有 `wcode_resident` 验证映射失败、重复登记、引用保护与解除失败的状态。离线测试不会执行重定位后的指令。
