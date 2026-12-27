# WCODE 实验

在仓库根目录运行。主机测试使用 Linux x86-64，C61/S3 实验使用独立、版本匹配的 IDF 和 SDK 补丁，详见 [分页实验说明](../../docs/code-paging.md)。下列复测文档针对 v6.1.1，普通主固件仍以根 README 的 v5.5.4 构建为准。先读同目录的 [Agent 测试说明](agent-test.md) 和 [报告模板](agent-output.md)。

- `probe` 把两页 RV32 代码都嵌入 C61。
- `radio` 仅在 C61 嵌入第一页，S3 提供第二页。两个程序使用相同的持久化分区，先运行 probe 会影响无线冷启动结果。
- `pair.h` 仅存构建目录，禁止纳入日志或提交。
- 旧式 WCODE PMA 模式与 WDSM PMA 互斥；使用共享 trap 页时可运行独立的 [PMA 双异常实验](agent-trap.md)。实验需在官方 ESP-IDF v6.1.1 独立副本应用 `firmware/patches/esp-idf-v6.1.1-c61.patch`，并用 `git apply --reverse --check` 核验；普通固件保持 SDK 原版，不在共用 SDK 上直接应用实验补丁。
