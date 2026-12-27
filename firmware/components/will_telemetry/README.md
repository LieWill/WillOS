# will_telemetry

在 WCP 所属任务调用 will_telemetry_sample 读取累计指标。启用集群时，CONFIG_WILL_TELEMETRY_PERIOD_MS 控制串口最短输出间隔，默认为 0。采样复用已有唤醒。CSV 前缀和字段顺序如下。

```csv
will_v2,now_ms,migrations,max_migration_ms,commit_us,scrub_queue_depth,poisoned_pages,tx_frames,retries,retry_ppm,rpc_ok,rpc_failed,rpc_timed_out,view_full,view_diff,view_fallback,view_bytes,storage_failed,backing_pages,allocated_pages,resident_pages,dirty_pages,segment_hits,segment_misses,segment_replacements
```

commit_us 是最近一次存储提交耗时。retry_ppm 为累计重传次数除以发送帧数再乘一百万。队列深度和中毒页数是瞬时值。比较两个区间时用同一次启动的计数差，按发送帧数归一化。串口采集时从 will_v2 开始截取。

页池字段只对 256×4 KiB 的普通软件后端有效，旧实验模式为0。resident_pages 是当前四个软件驻留段可索引的已验证本地页数，不是MMU/PMA权限数量；dirty_pages 是本次持有期间曾经写入（可写回调保守计入）的页数，无额外写回副本。
