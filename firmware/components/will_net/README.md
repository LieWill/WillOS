# will_net

## WCP 网络通信

提供可替换后端的 WCP 传输服务。当前板级后端使用 Wi-Fi STA 和 ESP-NOW，管理固定信道、配对节点、加密及收发。主机测试使用内存传输后端运行同一协议逻辑。

组件负责会话建立、心跳、帧认证、ACK/NACK、重传与去重，以及分片重组和 P0/P1/P2 优先级调度。发送接口成功表示数据已复制入队，异步完成回调报告传输结果。公共入口为 [wcp.h](include/willos/net/wcp.h) 和 [wcp_espnow.h](include/willos/net/wcp_espnow.h)。[测试与例程](../../../text/wcp/README.md)
