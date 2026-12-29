# 双 C61 peer-pages 迁移探针

此模式复用双板 network 采集器和 migration 工作负载，每方向先预热 4 次，再测量 100 次 4 KiB 页面获取。每次接收后逐字节核对内容，关闭稀疏编码；计时从调用 acquire 前到回调入口。日志中的 PEER_TOTAL 是整个运行期间的累计协议计数，而非单次迁移统计。计数包括建立及结束握手，不能直接当作稳态每秒流量。

在 ESP-IDF v6.1.1 环境、仓库根目录下分别构建两个角色（保持现有私有配对文件，仅用于本机构建）：

```sh
cd benchmarks/c61
export IDF_TARGET=esp32c61
idf.py -B build_peer1 -DSDKCONFIG="$PWD/build_peer1/sdkconfig" -DBENCH_NODE=1 -DBENCH_MODE=network -DBENCH_PEER=ON build
idf.py -B build_peer2 -DSDKCONFIG="$PWD/build_peer2/sdkconfig" -DBENCH_NODE=2 -DBENCH_MODE=network -DBENCH_PEER=ON build
```

设备识别和安全采集流程见 [双板说明](../README.md)。标准历史 v2 预设显式固定24 Mbps；要测当前生产默认HT20 72.2 Mbps，可将显式 PHY 两通道均设6（或关闭显式覆盖），解析器核对MCS7 SGI及实际HT20 SIG。历史HT40只可显式两通道均5且主信道6。采集完成后执行：

```sh
python benchmarks/peer/analyze.py runs/run01
```

分析器验证双方身份、协商参数、速率、样本顺序、重传和完整日志，输出每方向 P50/P95/P99、峰值及协议累计计数。无线空口占用、射频自动重传、误离线率和视图收敛时间无法从这一短测试独立确定；需要专门的无线抓包和长时测试。
