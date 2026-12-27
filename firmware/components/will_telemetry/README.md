# will_telemetry

在 WCP 所属任务调用 will_telemetry_sample 读取累计指标。启用集群时，CONFIG_WILL_TELEMETRY_PERIOD_MS 控制串口最短输出间隔，默认为 0。采样复用已有唤醒。CSV 前缀和字段顺序如下。

```csv
will_v1,now_ms,migrations,max_migration_ms,commit_us,scrub_queue_depth,poisoned_pages,tx_frames,retries,retry_ppm,rpc_ok,rpc_failed,rpc_timed_out,view_full,view_diff,view_fallback,view_bytes,storage_failed
```

commit_us 是最近一次存储提交耗时。retry_ppm 为累计重传次数除以发送帧数再乘一百万。队列深度和中毒页数是瞬时值。比较两个区间时用同一次启动的计数差，按发送帧数归一化。串口采集时从 will_v1 开始截取。
