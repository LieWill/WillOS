# 双 C61 加密单播 PHY 对照

使用与 c61 基准相同的私有 pair.h 和节点配置。构建时指定
`-DBENCH_MODE=network -DBENCH_PHY=ON`，分别配置 BENCH_NODE=1 和 2。
该选项用 phy.c 替换 suite.c，仅在隔离链路测试时开启。返回业务基准时显式指定
`-DBENCH_PHY=OFF`。HT40 探针使用上方副信道，需选择允许该组合的主信道（本次为 6）。

刷入两块板后，在装有 pyserial 的主机运行以下命令。等待两端启动后执行，脚本通过问号查询节点身份。
仅在两端均已确认使用本探针时执行。

```sh
python benchmarks/phy/run.py COM3 COM8 new-folder
python benchmarks/phy/summary.py new-folder
```

正反两轮，逐档双向串行，每方向每轮 64 组，每组连续提交 4 帧，
等待全部 MAC 回调。每帧为 1470 B 加密 ESP-NOW 载荷，含测试序号。
接收端按序号去重。吞吐量为对端唯一接收字节数乘 8 除以发送侧累计微秒。
P95 列取四次测量中最慢的一组 P95，每次测量统计 64 个四帧突发。
不包含 WCP 认证、重组或事务处理。MAC 回调失败数无法反映驱动内部重试次数。

逐档检查 capture.json 中配置返回值、发送回调速率、接收端帧格式与 SIG 字段。
HT20 与 HT40 共用 MCS7 SGI 枚举，必须另核对 HT-SIG 的带宽位。
按 24、54、72.2、114.7、150 Mbps 顺序请求 11g、11g、HT20、HE20、HT40。
仅凭配置成功或实测吞吐无法认定空口速率。混合速率时检查 changes 与 mismatch。

当前探针在 RAM 中显式启用 STA 的 he_mcs9_enabled。仅复查 HE 时给 run.py
追加 `--he-only`。开启该位也不能保证对端实际收齐，须核对两个方向的记录。
在初次测试使用默认 STA 配置的情况下，请将两轮结果分开保存。
