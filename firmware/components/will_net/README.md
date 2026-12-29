# will_net

## WCP 网络通信

提供可替换后端的 WCP 传输服务。当前板级后端使用 Wi-Fi STA 和 ESP-NOW，管理固定信道、配对节点、加密及收发。主机测试使用内存传输后端运行同一协议逻辑。

组件负责会话建立、心跳、帧认证、ACK/NACK、重传与去重，以及分片重组和 P0/P1/P2 优先级调度。发送接口成功表示数据已复制入队，异步完成回调报告传输结果。公共入口为 [wcp.h](include/willos/net/wcp.h) 和 [wcp_espnow.h](include/willos/net/wcp_espnow.h)。[测试与例程](../../../tests/wcp/README.md)

v6 安全短头会话将同目标同类的已排队终态 ACK/NACK 聚合（每批 2–5 条），保持逐消息去重和确认，不等待凑批。即时 RPC/FETCH 响应首片可在验证认证、peer、类型和事务匹配后释放原已发送单帧请求的传输槽；业务结果仍在完整响应后确认。延期和多分片请求保留显式确认。自适应安全短头中总片数不超过 6 的消息可在新连续分片后短暂合并进度报告（8 ms），完整消息仍需终态 ACK，缺口和重复片保留快速反馈。

## ESP-NOW 传输配置

`will_wcp_espnow_config_t.profile` 包含控制面和数据面的 PHY 与发送窗口，以及接收缓冲数量和 MAC 回调超时。各零值字段继承构建默认。**通用默认 P0/P1/P2 均固定 802.11n HT20 MCS7 SGI（72.2 Mbps）**，2.4 GHz、20 MHz、0.4 µs GI；不因对端数或信道6特例改变带宽。驱动在配置任何单播或认证广播peer前设置11b/g/n协议、BW20和主信道，校验带宽读回；peer add/mod、重连、认证广播、各lane发送使用同一有效速率，默认没有逐帧切速。保留 P0/数据窗 2/4、RX16、MAC回调看门狗1000ms及可靠性契约。

显式兼容模式：开启 `CONFIG_WILL_NET_EXPLICIT_PHY_PROFILE=y`，选择两条通道同为3（固定24 Mbps）、4（固定54 Mbps）、2（固定6 Mbps）或旧分层2/3。6表示HT20 72.2；旧HT40 150（5）仅两通道同为5且主信道6。直接提供非零 `profile.control.phy`/`profile.data.phy` 仍优先于构建默认，`custom_rate` 继续覆盖两个lane且不与实验PHY策略混用。旧保存 sdkconfig 的隐式旧默认不会悄悄沿用，不会静默降速。对于显式不同速率的profile，`WILL_ESPNOW_PHY_FIXED_DATA` 可选两面数据率，`WILL_ESPNOW_PHY_FIXED_CONTROL` 可选控制率；短反馈租约只作为试验，不自动启用。改变速率仍必须等待全局在途完成。

[2026-12-29 双C61对照](../../../docs/benchmarks/c61-20261229/README.md) 涵盖20 MHz六档迁移、54/HT20 72.2完整ABBA和HE20三档完整网络阶段，基于 b579fdd 隔离测试固件。72.2两个完整轮次迁移表现更稳定；54最后一轮长尾不能直接归因为PHY，HE20未显示更好综合性能。此默认是现有双板数据的工程选择，未重新测试正式默认，不能外推弱信号、多物理节点或满池Flash并发。历史6/24和标准固定24 v2 A/B预设仍可显式用于历史比较。

驱动 `cb_mcs7_sgi` 统计 MCS7 SGI callback 数据；C61 另记录 `rx_ht20_sgi7` 与 `rx_ht40_sgi7` 实际接收HT-SIG的不同带宽，单看回调MCS7无法区分20与40 MHz。速率、距离和发送窗口的影响需要实机验证；诊断计数不是独立空口抓包结果。

## 历史固定24 Mbps 可靠性诊断（独立候选）

以下接口仅改变本地策略，曾在固定24 Mbps独立测试并默认保持关闭。当前固定HT20默认不改变P0/数据2/4额度、线格式、会话、认证及可靠性契约。

- `will_wcp_set_feedback_grace(wcp, ms)`（0–50，试验20）：安全短头、自适应、可靠2–6片消息的初次成功提交有额外有界反馈服务余量。原单片RTO估计、时间上限、显式固定重试预算、已报告缺口的快补片及业务绝对截止不变。改变仅影响以后新片提交。
- `will_wcp_set_lane_preflight(wcp, true)`：支持该可选传输回调时，固定速率下在逐帧编码/认证前检查所选lane的实际额度；拒绝仍暂忙，保留原选定调度轮次。不会绕过业务优先级或扩大窗口。原 `window_busy` 可能被转移到 `window_preflight_blocked`，必须看两者合计和实际阻塞时长，不能单独将原计数下降当可靠性改善。
- `will_wcp_espnow_set_coalesced_wake(true)`：独立试验，RX实际数据FIFO与信用完成唤醒分离为二值事件，仍保持原owner和批处理预算。默认旧wake行为。
- `will_wcp_trace_t` 由调用者持有，附着期间必须保持其有效：记录 timer/fast、单/多片、全片已提交但未终态确认、收到重复片、RTO训练样本以及 ACK/NACK/WINDOW 最早代表项的生成到驱动成功提交等待（批合并不是逐项时延）。重新附着时重置控制槽戳；不用于更改协议决策。
- `will_wcp_espnow_diag_t` 中内部window拒绝/预检查拒绝/实际SDK BUSY分开。窗口阻塞时长仅从首次观测到拒绝至对应额度释放（重叠阈值计并集），不含未作具体lane尝试的max-window挡住时间。callback gap为SDK有在途时相邻信用完成的间隔（初次为入队至首次完成），不是某帧RTT或无线重试时长。RX queue delay为回调入队至owner取出软件时延，聚合统计不能证明具体ACK何时相对于某次重试到达。

## 多片自适应RTO、反馈优先与信用事件（独立本地候选）

历史固定24 Mbps A/B 保持2/4驱动窗、短头线格式、认证和事务契约。以下三个owner开关可独立测试或组合，不需要升级对端协议。当前生产固定HT20入口延续默认信用事件；通用WCP零初始化和历史A/B探针保留独立旧基线，其余两个候选默认关闭：

- `will_wcp_set_multi_rto(wcp, true)`（或 `CONFIG_WILL_NET_MULTI_RTO=y`、显式配置 `multi_rto`，默认关闭）：per-peer 按2–3、4–6、7+片三类独立RTT均值/方差/RTO。安全自适应可靠多片从对应完整初发或累计连续WINDOW进度的真实新片锚点取样；单帧估计不污染，滚动窗口稳定锚点不会被后续新片覆盖，Karn排除任何重传歧义及失败提交；重连清空学习。初值至少60ms并参考单帧RTO，估计20–500ms上限、事务首发后1500ms及业务绝对期限不延长，固定重试预算不变。短头≤6片、全片已提交无明示缺口且余量充足时，仅一次最高未确认片探测，其他初发片最多暂缓20ms；确切缺口立即快补；真实多片丢失回归正常计时。估计器不自动和旧静态grace叠加。
- `will_wcp_set_feedback_priority(wcp, true)`（独立候选默认关闭；默认内部控制先送最多4帧然后尝试应用 P0/P1/P2=4:2:1，并非无界反馈插队）：仅同目标同epoch范围内，ACK/NACK/WINDOW可最多连续越过两项普通TIME/HB维护；不跨不同对端、任期、加入/离开、CANCEL或其他反馈依赖；最多4个内部控制服务再尝试应用层，原weighted lane公平不变。认证短头的连续进度合并有界，缺口立即报告，大于窗口的完整前缀边界及时反馈，重复片不会延展紧急截止。保留合并后的真实最新bitmap及既有终态应答/重放。
- `will_wcp_config_t.credit_wait`／`will_wcp_set_credit_wait(wcp, true)`：固定24生产入口默认开启，`CONFIG_WILL_NET_LEGACY_CREDIT_POLL=y` 可回退。原显式split/custom/lease及低固定速默认保留旧等待，其他兼容固定PHY应用可明确请求。可支持事件语义的固定PHY transport先检查实际选中lane信用；第一次具体拒绝或通用max窗阻挡且有在途callback/watchdog保证时才装入等待门。pending仍阻塞时跳过重复选队、编码、认证和SDK提交；真实未来RTO、绝对期限、member、RPC、反馈定时、watchdog及应用服务仍可唤醒；SDK错误但无保障回调时允许有界普通重新尝试。旧FIFO完成wake marker不再占8个实际RX帧预算，同时有总dequeue上限。不会扩大2/4窗口、让其他lane填补被阻塞的选定轮次或改变接收认证。可使用原transport无该可选callback，开关将拒绝而非假装有事件。
- `will_wcp_receive_observed` 将本地回调入队和owner派发微秒时间随帧带入。只有安全认证验证和对应live peer/lane/sequence/ticket、ACK或确认该片的fresh WINDOW命中才计数；仅保存调用者trace中的最近一次实际成功重传决策，严格enqueue<retry<dispatch计作本地晚派发（相同时间或边界记歧义）。这是保守的可观测下界，不证明未命中是RF丢包，非空口重传。
- 窗口指标 `window_busy` 与 `window_preflight_blocked` 同类合计、真实阻塞区间并集/信用门装入、抑制、释放数分开；真实SDK BUSY仍另列。无事件/无可信回调时不抑制重要截止。主机模拟的信用释放和实际SDK回调不相等。
