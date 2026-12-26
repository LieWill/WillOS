# WCODE 实验

在仓库根目录运行。主机测试使用 Linux x86-64，C61 实验使用独立 IDF。先读同目录的 [Agent 测试说明](agent-test.md) 和 [报告模板](agent-output.md)。

- `probe` 把两页 RV32 代码都嵌入 C61。
- `radio` 仅在 C61 嵌入第一页，S3 提供第二页。两个程序使用相同的持久化分区，先运行 probe 会影响无线冷启动结果。
- `pair.h` 仅存构建目录，禁止纳入日志或提交。
- WCODE 和 WDSM 的 PMA 实验配置互斥。禁止在共用 SDK 上直接应用补丁。
