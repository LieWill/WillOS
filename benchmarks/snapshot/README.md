# 同对象多字段快照实验

## 独立验证

从仓库根目录构建。只编译跨度规划与结果拼接，不链接 Runtime 或无线驱动。

```sh
gcc -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined \
  -Ifirmware/components/will_common/include -Ifirmware/components/will_wdsm/src \
  benchmarks/snapshot/standalone.c -o /tmp/will-span
/tmp/will-span
```

系统集成测试使用 tests/wcp 的 wcp_fetch_batch，覆盖本地和三节点远程读取、描述符复用、超时和错误输出保护。

## 双板专项

按[双板说明](../README.md)配置两角色和配对文件。独立构建目录中使用
`-DBENCH_MODE=network -DBENCH_SNAPSHOT=ON`。采集沿用 network 的 capture.py。
此固件只跑快照专项，正常 network 和 full 套件使用另一构建目录且不开此选项。

```sh
python benchmarks/snapshot/analyze.py <采集目录>
```

节点 2 初始化 4096 B 对象。节点 1 读偏移 0、16、32 的三个 4 B 字段。
A 在同一轮提交三个普通 fetch，复用已有请求合批。B 提交一个 fetchv。
四对预热后按 AB、BA 交替记录 100 对。测量从调用前至最后一个所需回调入口，逐字节校验。
测试期间要求目标对象所有者和 ownership 版本保持为 2 和 1。结束握手迁移独立标记页。
节点 1 的 tx、rx、retry 是提交前至回调内的 WCP 计数差，可能含其他控制帧，也可能漏掉回调后的 ACK。
两个方案的输出均为 12 B，B 传回 36 B 连续对象数据。A 的三个结果可来自不同复制时刻。
该实验不能推断跨对象读、稀疏大跨度、写迁移或单次普通连续区间读取的收益。
