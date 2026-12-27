# will_net

## WCP 网络通信

提供可替换后端的 WCP 传输服务。当前板级后端使用 Wi-Fi STA 和 ESP-NOW，管理固定信道、配对节点、加密及收发。主机测试使用内存传输后端运行同一协议逻辑。

组件负责会话建立、心跳、帧认证、ACK/NACK、重传与去重，以及分片重组和 P0/P1/P2 优先级调度。发送接口成功表示数据已复制入队，异步完成回调报告传输结果。公共入口为 [wcp.h](include/willos/net/wcp.h) 和 [wcp_espnow.h](include/willos/net/wcp_espnow.h)。[测试与例程](../../../tests/wcp/README.md)

## ESP-NOW 传输配置

`will_wcp_espnow_config_t.profile` 包含控制面和数据面的 PHY 与发送窗口，以及接收缓冲数量和 MAC 回调超时。每个零值字段继承 Kconfig。默认 P0 采用 802.11g 6 Mbps 和两个发送槽，P1/P2 采用 802.11g 24 Mbps 和四个发送槽。接收深度默认 16，回调看门狗默认 1000 ms。兼容字段 `custom_rate` 可为两类流量指定同一驱动速率。

可选 PHY 包括 802.11b 1 Mbps 和 802.11g 6、24、54 Mbps。切换对端速率前等待在途 MAC 发送完成。没有报文时，回调看门狗也能唤醒服务任务。速率、距离和发送窗口对实际链路吞吐的影响需要实机验证。
