# WCP 与 WCODE Flash V3 接口说明

本文描述本地调度与 Flash 加载接口；WCP 线格式仍为 v8，未新增协议字段。分页执行属于实验功能，其适用范围和约束见 [分页实验](../code-paging.md)。

## WCP 发送与接收

控制与数据使用独立的发送信用额度，分别为 2 和 4；控制帧可以在数据受限时继续排空。信用返回通过发送完成事件或有界看门狗唤醒网络 owner。普通唤醒与 RX 信用模式是不同机制：在该模式下，owner 可在重传超时（RTO）处理前额外处理有界数量的接收帧，并刷新单调时钟，再判断期限。该机制不改变真实截止时间、协议认证或线格式。

WCP 和 runtime 的状态由各自 owner 任务驱动；调用者应遵守传输接口的线程归属和回调约束。信用不可用时不得假设消息已发送，可靠消息仍以完成回调为准。

## WCODE 配置与加载

在启用相应分页功能的构建中，loader 使用 `will_wcode_start_configured(manifest, &config)` 启动。配置包含：

| 字段 | 用途 |
| --- | --- |
| `pull` | 同步分页读取回调，也是异步路径的回退 |
| `async_pull` | 以值传入的 `will_code_pull_async_t` 回调对 |
| `batch` | 每页传输批量限制回调 |
| `planner` | 可选分页请求规划回调 |
| `io` | `will_code_write_options_t`，配置写入与预擦除 |
| `ctx` | 回调共享上下文 |

manifest 及回调上下文在使用期间必须有效。异步 begin 成功后，其目标缓冲区由该次请求占用，直到同一 loader 任务调用 finish 并返回，包括失败和取消路径。已有启动封装使用 1 KiB 内部 bounce 缓冲区。

加载器先验证本地 Flash 中的候选页，再考虑调用 planner 或远端拉取。本地读取或哈希计算发生错误时保留索引并返回错误；摘要不匹配时才重新获取。下载页必须通过校验与提交后才能发布映射。写入可使用最多 1 KiB 的内部 bounce 缓冲区；缓冲不可用时回退到原有写入分组。配置的写入粒度与缓冲大小须满足接口声明中的对齐要求。

启用 planner 时，依据当前传输限制选择对齐批量及末尾长度，减少请求数和分片数；限制只是快照，每次请求仍需验证实时对端限制和认证。未启用时保留固定批量路径，规划不会引入并行请求或新线格式。

## 显式后台预擦除

`io.preerase` 只启用预擦除能力，不会自动启动后台任务。由 loader 在执行作用域之间调用 `will_wcode_background_step(bool demand, bool idle, bool pressure)`；每步最多擦除一个 4 KiB 单元。空闲条件不足或存在压力时暂停，需求消失时丢弃准备令牌。预擦除不能绕过页校验或提交。

runtime owner 可通过 `will_runtime_background_sample` 采样并发布后台工作条件，loader 使用该快照决定何时调用 step。采样是建议而非资源预留，后台工作每一步都应重新检查；必要的代码获取及协议进度不能依赖此门控。

## 验证范围

本文只说明接口与设计边界；本次文档更新未运行测试或构建，也不对性能作出结论。

## Runtime 接入与计数口径

启用 CONFIG_WILL_CODE_FAULT 后，可在独立加载任务的空闲回合调用 will_runtime_code_background_step(runtime, demand)。每个有需求的回合通过 will_runtime_post 请求一次压力快照，网络任务只负责采样，擦除发生在调用任务。网络服务必须保持运行，关闭 Runtime 前先停止调用。没有后续加载需求时传入 false 以撤销令牌。

- fault_total_us 是 lazy acquire 进入慢路径至完成映射的累计墙钟时间，包括慢路径失败；lookup_us 统计慢路径查找（均不包括可能发生的短暂热命中探测）。已经校验且仍处于映射态的页只更新 mapping_hits 等计数，不读取计时器、不重复哈希；仍核对 manifest 身份及显式 plan 的有效性。不计时热命中须由外层基准统一批量测量。plan_wait_us、verify_us、write_us 用于分段归因；流水化时 pull_us 与写入重叠，不能直接相加。
- erase_sector_count 以数据区 4 KiB 为单位，整页成功计 16。erase_page_count 只统计整页擦除调用成功数。preerase_discarded 记录预擦令牌丢弃。正常索引提交时把各槽新增擦除量向上折算成页写入 wear。重启会丢失尚未提交的增量，后端失败且实际擦除量未知的操作不计入。
- install_success_count 以索引提交为界。read_errors、hash_errors、corrupt 分别表示读回失败、摘要计算失败和摘要不匹配。min_internal_free 和 min_largest_internal 是尝试内部中转时的采样低值。
- WCP 的 credit_wait_ms 按控制组与数据组累计 owner 观察到的等待区间，两个区间可能重叠。2 和 4 是共享在途计数的两条准入阈值，不能相加。
- 每轮先处理最多 8 个接收帧。启用信用等待且存在定时重传和积压时，再处理最多 4 帧。feedback_due_retry_avoided 统计加读期间收到的已到期且提前入队的有效反馈候选，不能据此推断实际空口节省量。
- 规划器在等长且按 4 字节对齐的前批与可变尾批范围内搜索。64 KiB、安全紧凑 1470 B、分片步长 1438 B 和 1 B 响应头时，8 个 7188 B 前批加 8032 B 尾批对应理论 46 个数据片。
