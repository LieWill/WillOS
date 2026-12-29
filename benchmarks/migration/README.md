# 4 KiB 稀疏页迁移实验

## 独立验证

在仓库根目录运行以下命令，仅引用编码头文件。

```sh
gcc -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined \
  -Ifirmware/components/will_wdsm/src benchmarks/migration/standalone.c -o /tmp/will-sparse
/tmp/will-sparse
```

检查位图、截断、重复内容、随机块数、整页重建以及密集页回退。独立程序的分片示例使用安全紧凑帧和普通 20 B 迁移头。实际发送侧还会按当前事务加入合并准备头，使用真实协商值。

## 双 C61 无线验证

按[双板说明](../README.md)配置私有配对文件和角色，分别在新构建目录使用
`-DBENCH_MODE=network -DBENCH_MIGRATION=ON -DBENCH_SNAPSHOT=OFF`。
若复用 PHY 探针目录，追加 `-DBENCH_PHY=OFF`。历史 v2 预设显式固定24 Mbps（两通道均3）；
若验证当前生产默认HT20 MCS7 SGI 72.2 Mbps，请将两通道均设6（显式覆盖开启，或使用生产默认）。历史HT40只能显式两通道均5且主信道6。专项日志整数72表示72.2 Mbps，解析器另核对实际MCS7 SGI与HT20/40接收SIG。
保持两板角色、固件配置和供电一致，使用 network 模式 capture.py 采集。
专项只测迁移，使用专门的解析器。

```sh
python benchmarks/migration/analyze.py <采集目录>
```

节点 2 初始化页面，每轮先 2→1 再 1→2。每方向预热 4 次，再以原始、稀疏、稀疏、原始为一组交替采样 100 次。
每对同方向使用相同内容，跨对改变非零块的位置和数据。每页 64 个块中有 16 个非零块。
计时从目标调用 will_mem_acquire 前到完成回调入口。回调在计时结束后逐字节验证整页，再写入下一次发送内容。
独立标记页用于启动校验和结束握手。两端各要求 52 次稀疏发送和接收，节省 159328 B 对象载荷，计入预热。MAC 回调、速率、日志摘要和样本顺序由解析器核对。

该负载评估稀疏页的端到端迁移收益。稀疏页节约的字节数排除了协议头、ACK、重传、事务控制和无线介质开销。
满页非零数据、保护窗口和不同大小对象的延迟不能由此推断。
