# WCP v8 线格式及状态机

v8 新增预暂存请求和合并迁移消息。v7 在 PREPARE 的新所有者字段高位增加复制授权模式，禁止与 v6 混部。帧头长度、目录布局和 WAL 均未改变。v6 保留 v5 的 QUORUM 视图确认公告，新增同对端 ACK/NACK 聚合、立即响应的传输确认优化和事务/Fetch 合批；线格式与旧版不兼容，集群所有节点需一起升级。帧认证仍沿用原有密钥派生标签。

基础帧为 40 字节固定头、载荷，再加安全模式下的 16 字节标签。多字节无符号字段均用小端序。帧要求总长度精确匹配，保留位必须为零，版本不兼容时丢弃。

| 偏移 | 长度 | 字段 |
| --- | --- | --- |
| 0 | 2 | ASCII `WC` |
| 2 | 1 | WCP 版本 8 |
| 3 | 1 | 消息类型，唯一注册表见 `message_id.h` |
| 4 | 1 | 低两位为优先级，位 2 为可靠，位 3 为认证 |
| 5 | 1 | 来源 ID |
| 6 | 1 | 目的 ID |
| 7 | 1 | 固定头长度 40 |
| 8 | 4 | 帧或逻辑消息序列号 |
| 12 | 4 | 事务号或内部报文的关联序列号 |
| 16 | 8 | 发送节点启动代次 |
| 24 | 8 | 接收节点启动代次，JOIN 可填 0 |
| 32 | 1 | 片号，从 0 开始 |
| 33 | 1 | 总片数，单帧填 1 |
| 34 | 2 | 当前载荷长度 |
| 36 | 2 | 非末片的固定长度，单帧填 0 |
| 38 | 2 | 保留 |

认证密钥为 `HMAC-SHA256(LMK, "WillOS WCP v1 auth")`。帧标签取以该密钥对头和载荷计算 HMAC-SHA256 的前 16 字节。安全模式同时启用链路加密。节点禁止广播。

## 大帧协商与短头

帧预算为 0 时使用后端能力，最大 1470 B。支持大帧的节点在 JOIN 事务号高 16 位写入 `0x5743`，低 16 位写入本地预算。双方都支持大帧时，JOIN_REPLY 载荷为回复方预算（小端 16 位）。空回复按 250 B 处理，发送时取本地与对端上限的较小值。v7 保留该扩展。单独指定 250 B 可强制使用基础格式。

安全会话协商出大于 250 B 的预算后，除 JOIN 与 JOIN_REPLY 外采用短头。字节 0 为 `0xd6`，字节 1 为消息类型，字节 2 为标志（位 7 表示分片），字节 3 的高低半字节依次为源和目标。偏移 4 和 8 各存 32 位序号和事务号。分片在偏移 12 追加片号、总片数及 16 位步长。载荷长度由实际帧长推得。收端按已建立的会话还原完整双代次和基础头，验证 16 B HMAC 后才处理。单帧载荷上限为预算减 28 B，分片步长为预算减 32 B。1470 B 模式分别为 1442 B 和 1438 B。250 B 安全基础头模式两者均为 194 B。通过 will_wcp_peer_limits 获取各对端的实际值。

ESP-NOW 当前默认 P0/P1/P2 采用固定 802.11n HT20 MCS7 SGI 72.2 Mbps（2.4 GHz、20 MHz），所有配对节点数相同；启动、重连、认证广播与常规peer lane均使用同一速率，不逐帧切速。显式 `WILL_NET_EXPLICIT_PHY_PROFILE` 兼容原6/24及固定24/54等，应用的非零 profile 或兼容的 `custom_rate` 与 `rate` 可覆盖配置。速率是本地 PHY 策略，不改变 WCP v8 线格式、认证、持久epoch、ACK/重传/事务合同。P0/数据面默认分别允许两个/四个提交等待回调，额度共享，同一个射频信道仍串行发送。回调只回收额度、唤醒 owner 并累计链路结果。固定HT20生产入口默认信用事件等待：选中lane确实无额度且在途回调/看门狗保证唤醒时，保留选中轮次、暂停重复认证/提交及无意义的即期发送检查，真正的未来 RTO、业务绝对期限、成员/反馈/回调看门狗和应用服务截止仍然处理；RX完成标记不消耗实际8帧接收预算。显式旧分层、自定义/租约及较低固定速保留旧等待，兼容固定速可显式请求，`WILL_NET_LEGACY_CREDIT_POLL` 可将生产默认回退。发送队列使用 24 个 256 B 内联缓冲和 4 个 8192 B 大消息槽。每实例仍由单一任务驱动。

## 状态与处理

- 节点对配置表内的离线 Peer 发 JOIN。JOIN_REPLY 回显挑战序列号并绑定目的启动代次。双方各自完成探测后接纳数据。可靠业务和新确认刷新保活计时，近期双向活动可推迟心跳。默认 1 秒心跳，连续 3 个周期未见更新则标为离线。接纳新代次时清理旧收发状态。真机启动代次提交到 NVS 成功后才允许联网。
- 可靠发送按对端和优先级分配序列号。ACK、NACK、WINDOW、CANCEL 通过事务号关联原逻辑消息，载荷首字节记录原优先级。WINDOW 后跟 64 位已收位图。安全短头会话同目标、同启动代次、同类型的已排队 ACK 或 NACK 可直接合并：单条继续使用原 1 字节优先级；聚合 2–5 条时每条为 1 字节原优先级＋4 字节原序号，头部事务号等于首条序号。整体校验长度、优先级、非零序号与去重后才逐条确认实际发送槽。无需等待凑批。已排队的 WINDOW 位图按位 OR 合并，终态确认可替代同消息未发进度确认。重复已接纳消息返回 ACK，重复拒绝消息返回 NACK，处理器仅执行一次。去重使用每个对端、代次和优先级的 64 序号窗口。发送方按实际发送的序号保护尚未确认的可靠消息，允许单帧消息先于排队的分片消息发送。跨节点重启的应用效果需要由上层持久化。
- 基础模式最多 4 片在途，短头模式最多 6 片。短头模式合并 WINDOW，末片有缺口时等待 1 ms，其余片通常等待最多 4 ms。安全短头且采用自适应重传、总片数不超过 6 的消息，在收到新的连续前缀时延后 8 ms 报告进度，最后一片完整到达时立即终态确认；缺片、重复片、多窗口及固定重传模式保持快速反馈，每次延后必须收到新片。全零位图表示重组槽忙，发送端暂缓 30 ms。收到 WINDOW 后只补未确认片；终态 ACK 丢失时，通过最后仍待确认的片重新取得 ACK。默认首次 RTO 为 60 ms，按对端使用未重传单帧的 RTT 更新 SRTT 和 RTTVAR，取 SRTT + 4 × RTTVAR，限于 20 至 500 ms。重传按指数退避，首次发送后 1500 ms 为重试预算。显式设置非零 retry_ms 时沿用固定初值和 4 次发送上限。位图显示后续片已到时，每个缺口可提前补发一次。取消后本地立即发出完成回调并释放载荷，远端尽力停止重组。向同一对端发送的分片消息按排队顺序逐条发送。同一优先级下，序号更大的分片消息可以替换尚未完成的旧消息。不同优先级的序号相互独立。若上一条分片消息已取消或超时，发送方在切换优先级发送下一条分片消息前会尝试补发一次 CANCEL。若取消消息连续丢失，旧重组仍由超时机制回收。已完成的业务需要由业务层补偿。失联、取消、冲突和超时均会回收重组槽。
- 调度按 P0/P1/P2 的 4:2:1 权重轮转。内部控制（ACK/WINDOW/成员/取消等）先服务，连续发送 4 帧后优先尝试已到发送时机的应用消息；所有权协商继续走P0。更激进的同peer/epoch有界反馈插队、按2–3/4–6/7+片独立的自适应多片RTO和一次终态探测均为可选本地策略（默认不启用，`WILL_NET_MULTI_RTO` 或 owner API明确开启），不改原线格式、认证、快速补片、Karn无歧义采样条件、绝对期限及事务合同。时钟请求载荷为标记 0 和 t1，响应为标记 1 和 t1/t2/t3，t4 由接收任务采集。时间以单调毫秒计，偏差通过双向时间差估计，漂移由连续样本估计。超龄样本失效后恢复普通调度，时隙默认关闭。P0 和内部控制帧均绕过时隙。
- RPC 请求载荷包括 8 字节对象 ID、4 字节版本或代次及业务体。基础响应包括 1 字节业务状态、4 字节 CRC-32 和业务数据。短头会话省去 RPC 的 CRC-32，立即排队的可靠响应可兼作单帧请求确认；若响应分片，安全短头会话实际收到的新鲜、认证且类型/peer/事务号匹配的首片只完成原请求的传输确认，业务仍等待完整响应校验。多分片请求保持明确 ACK，延期或批量 Fetch 请求也保留明确 ACK。重复请求仍用重放记录回复。响应本身仍需可靠终态 ACK。页面读的业务体为 4 字节偏移和 4 字节长度；提交为 4 字节偏移和数据；代码读取为 4 字节块号；任务体由应用定义。CRC 覆盖响应业务数据。收到业务响应前，普通 ACK 只结束网络重传。

## 单主节点与事务

主固件在 `menuconfig` 的 WillOS WCP 菜单启用 `WILL_WCP_ENABLE` 和 `WILL_CLUSTER_ENABLE`。全组配置一个固定 `WILL_MASTER_ID` 和相同的 `WILL_ROSTER`，位 0 至 7 分别表示节点 1 至 8。每板在 `firmware/main/wcp_local_profile.h` 配置 `local_wcp` 与 `local_radio`，启用安全模式，填入真实 MAC、PMK 和 LMK。`will_member_configure_mesh` 校验每台设备配齐全部其他成员（每对设备单独配置相同的 LMK，不同设备对使用不同 LMK），并自动分配协调者、工作节点和时钟参考角色。主节点最多带 7 个从节点。

成员名册固定。视图版本高 16 位为任期减一，低 16 位是本任期内的视图序号。接收端核对领导者 ID、启动代次与任期。默认全员同步，启用 Quorum 时允许含领导者的严格多数继续服务。离线成员保留在名册中，尚未发现的成员可使用零代次。切换领导者需外部协调，见[成员接口](../../firmware/components/will_member/README.md)。

| 消息 | 类型号 | 载荷 |
| --- | --- | --- |
| VIEW | 21 | 使用全局地址的节点在请求和应答前都附加 16 字节布局头。从节点只发该头，主节点用事务号传视图版本，头后发送 1 字节名册、8 个 64 位启动代次和快照 |
| PREPARE | 22 | 4 字节视图版本、4 字节期望代次、1 字节资源号、1 字节新所有者（位 7 为直连标志，低 7 位为节点号）、4 字节预期所有权版本、4 字节对象大小、4 字节剩余毫秒、1 字节请求节点、4 字节请求 ID |
| COMMIT | 23 | 4 字节视图版本、1 字节请求节点、4 字节请求 ID、1 字节页号 |
| ABORT | 24 | 4 字节视图版本、1 字节页号 |
| VOTE | 25 | 4 字节视图版本，关联原事务号 |
| PREPARE_BATCH | 39 | 4 字节共同视图、1 字节数量（2–3）；每项 4 字节独立事务序号＋原 PREPARE 除视图之外的 23 字节 |
| VOTE_BATCH | 40 | 4 字节共同视图、1 字节数量（2–3）；每项 4 字节独立事务序号 |
| DECISION_BATCH | 41 | 4 字节共同视图、1 字节数量（2–3）；每项 4 字节独立事务序号、1 字节提交标志、1 字节页号、1 字节请求节点与 4 字节请求 ID；撤销时后两项置零 |

同一对端、相同视图且本轮已就绪的 2–3 个独立事务可以共用 P0 可靠批报文（PREPARE_BATCH 39、VOTE_BATCH 40、DECISION_BATCH 41）。头部事务号为首项事务序号，批头为 4 字节共同视图＋1 字节数量。PREPARE 条目为 4 字节事务序号、原 PREPARE 的后 23 字节；VOTE 条目仅为 4 字节事务序号；决议条目为 4 字节事务序号、提交标记、页号、请求节点、4 字节请求 ID（ABORT 请求节点和 ID 为零）。先校验完整批头、长度、序号及页号；每项执行原来的冻结、投票、授权、目标就绪和持久化决议。一个共享传输票据由独立上下文持有，按事务序号/视图区分槽复用；收到失败决议确认触发 VIEW 修复。单条或不适合合并的消息走原格式，不延迟凑批。

普通 256 页的 16 字节布局头为 1 字节零标记、1 字节布局版本（2）、2 字节资源数、8 字节基址、4 字节逻辑页大小。旧的小目录布局版本为 1，第 2、3 号字节分别为资源数与目录编码版本。多字节整数采用小端。双方在安装快照或接受同步请求前逐字节比对。独立使用未绑定地址的成员服务时，无布局头，从节点请求为空。

启用 Quorum 时，所有成员必须使用相同策略。领导者发送的全量和差量 VIEW 在可选布局头之后、原载荷之前加 4 字节非零快照标记。领导者收到该快照 ACK 后，使用相同 VIEW 类型和事务号发送参与掩码公告：可选布局头、4 字节已确认快照标记、1 字节零标记、1 字节已确认成员位图、4 字节非零公告序列号。去掉快照标记后，6 字节公告与至少 9 字节的差量载荷长度不同。接收端仅接受当前领导者、启动代次、视图版本及本机已安装快照标记匹配的公告，忽略更旧序列。领导者在节点确认参与掩码后才把它纳入投票。公告和撤销通过网络异步传播，并不提供瞬时的全局撤销或领导者租约。全员策略的 VIEW 载荷不变。

布局头一致时，VIEW 正文首字节为零表示差量，后跟 4 字节基线版本、4 字节基线序号和若干三字节变更。每项为严格递增的 2 字节正文偏移和 1 字节新值。全量安装将序号设为 1，每次差量安装后加一。差量必须短于全量，版本差不超过 4。接收端先重建完整正文，再执行代次和目录校验，拒绝的差量触发全量重发。

事务控制使用 P0 可靠单播。主节点向本次选定的从节点并行发起预留，直连模式允许在收票期间预复制，收齐同一视图的全部业务投票并确认目标就绪后将目录写入 NVS，再通知各节点提交。缺票、冲突、超时、视图变化或主动撤销会终止准备。决议通知失败会触发重新同步。普通256页的布局版本2快照包含主节点启动代次、事务序号、32B位图及每个历史页13B资源记录（最少200B含零填充，最多3372B），全部收齐并验证后一次安装。带16B布局头、65B成员体及可选4B Quorum令牌的最大全量为3457B（旧16页实验最大305B）；使用现有WCP可靠分片（1470或250B视协商结果），不会以部分快照宣布同步。小快照保持原差量兼容，大快照全量回退。新旧布局禁止混用。每个目录项依次为 1 字节所有者、4 字节分配代次、4 字节所有权版本、4 字节对象长度。内置 NVS 存储要求布局一致，旧的无布局目录须先迁移。详见[升级说明](../../firmware/components/will_txn/README.md)。主节点重启后从 NVS 恢复已提交目录，以新的启动代次覆盖旧预留。NVS 写入结果不确定时冻结服务，由上层选择恢复方式。自定义 `save` 返回 false 应保证旧目录仍然有效。

在 WCP 所属任务中调用 `will_txn_poll`。主节点通过 `will_txn_get` 查询资源（默认 0–255，按实际配置检查 `page < WILL_TXN_RESOURCES`，通过检查后才转换为 8 位线格式），调用 `will_txn_begin` 时传入预期代次，所有者填成员 ID 表示申请，填 0 表示释放。申请和释放递增分配代次。托管对象迁移通过 will_txn_change 仅递增所有权版本。不同页最多并行处理三笔事务，同页互斥，竞争请求返回 BUSY，过期代次返回 REJECTED。`will_txn_state` 表示本地决议，主节点 `will_txn_ready` 表示可开始下一笔。预留期间从节点暂停读取相关条目。服务管理资源归属和代次，实际页面内容由上层维护。

## 所有权

每个核心实例由单一任务或线程驱动。ESP-NOW 后端的 Wi-Fi 回调仅填充 RX 槽并投递槽号，协议与上层回调在 `will_wcp_espnow_step` 所在任务执行。应用调用应投递到同一任务。处理器与完成回调只能在返回之前借用输入，可从回调调用发送。生命周期和轮询函数从该任务的主循环管理。停止后重新创建实例并使用新的持久化启动代次。

无线初始化或加密配置失败会关闭已取得的 Wi-Fi 资源。驱动发送超出 1 秒无完成回报会终止后端工作循环，由应用停机或重新创建网络实例。队列满立即返回 BUSY，调用方可在后续轮询重试。

RPC、页面请求和事务从发起时开始计时，使用 WCP 与对应服务最近一次轮询时间中的较大值。RPC 和远程页面请求只接受在截止时间前处理的响应。业务已经执行但响应无法排队时，发起方也会收到超时结果，因此超时后需要核实远端操作是否生效。

### 逻辑页面操作

`WILL_WCP_ADDR_REQ` 和 `WILL_WCP_ADDR_RESULT` 分别使用编号 26 和 27，均为可靠 P0 消息。请求载荷依次包含 4 字节视图版本、4 字节页面代次、2 字节事务超时毫秒、1 字节页号、1 字节操作（0 释放，1 申请，2 迁移）、4 字节对象长度、4 字节预期所有权版本。节点身份来自 WCP 会话。响应载荷包含 4 字节原视图版本、1 字节页号和 1 字节结果（0 已提交，1 无效，2 忙，3 离线，4 拒绝，5 过期，6 I/O 错误，7 超时，8 取消，9 未找到，10 空间不足）。请求 ID 通过 WCP transaction 字段承载。主节点按源节点和启动代次缓存最近请求结果。

### 直连迁移

四种迁移消息均可靠发送，transaction 为 PREPARE 的事务序号。公共前缀包含 8 字节主节点启动代次和 4 字节视图版本。两端的启动代次由 WCP 帧头携带。PREPARE 已确定页号、分配代次、所有权版本、源、目标和长度。

| 消息 | 编号 | 方向 | 优先级 | 公共前缀之后的字段 |
| --- | --- | --- | --- | --- |
| MOVE_TRANSFER | 31 | 主节点 → 源（仅未将授权合并进 PREPARE 的流程） | P0 | 4 字节剩余毫秒 |
| MOVE_DATA | 32 | 源 → 目标 | 对象超过 4096 B 用 P2，其余用 P1 | 4 字节偏移、4 字节本批数据 CRC-32、1 至 8172 字节数据 |
| MOVE_READY | 33 | 目标 → 主节点，表示已验证完整暂存数据，不代替 VOTE | P0 | 无 |
| MOVE_FAILED | 34 | 源或目标 → 主节点 | P0 | 1 字节原因码 |

普通 256 页 WDSM 的迁移若源非主节点，可在 PREPARE（包括批条目）的新所有者字段置位 `0x80`。主节点收到目标 VOTE（非传输 ACK）后才允许把该条目发给源；目标为本机时用本地成功预留。每一项分别检查，不得将未满足条件的源 PREPARE 混入批次。源校验元数据并冻结后直发 DATA，不再接受 MOVE_TRANSFER。其他成员继续投票。仍须同一视图的全部参与票、目标 READY 和成功的目录持久化才能提交。未置位或源为主节点时沿用原全票后授权流程。

WCP v8 帧禁止与 v7 及更早版本混部；所有节点应停止新事务、确认决议和目录收敛、备份业务载荷后整组切换。目录布局和 WAL 不变，无需清除 NVS。详见[内存模型](../memory-model.md)。

每批通过 WCP 分片窗口连续发送，收到该批 ACK 后推送下一批。以 250 字节帧预算和 16 字节认证标签计算，4096 字节数据加 20 字节迁移头分成 22 片。主节点作为第三方时不经手数据或分片确认。失去直连时不回退到中继。有效的失败报告会中止准备，缺少目标就绪报告时由主节点超时撤销，端点必须等待决议或目录同步。远程代码数据也走 P1，事务和线程创建结果等控制消息走 P0。

新的 API 使用方法和超时语义见 [内存模型](../memory-model.md)。

## WDSM V2 会话与发送池

全组同步升级。v4 在 COMMIT 和 ABORT 末尾增加页号，并支持增量 VIEW。v3 节点需同步升级。250 B 仅限制帧预算。可从原带布局目录迁移到 WAL 与双槽快照。

可靠 VOTE 入队后可确认对应 PREPARE。请求方收到 COMMIT 后还要核对请求节点、ID、当前会话和版本，在本地发布成功且请求仍有效时由目录轮询完成回调。协调者继续跟踪提交确认。失败可以通过 ADDR_RESULT 返回。传输确认不能代替 MOVE_READY 或提交决议。

MEM_FETCH（35，P0）以 transaction 携带非零请求 ID。35 字节请求依次包含主节点代次（8）、视图（4）、所有者代次（8）、分配代次（4）、所有权版本（4）、页号（1）、偏移（4）、长度（2）。MEM_FETCH_RESULT（36）回显该头并追加 1 字节结果，成功时再附加指定字节。单帧响应使用 P1，可靠入队后可隐式确认请求。分片响应使用 P2；即时安全短头单请求可以由认证回复首片完成传输确认，延期及批请求保留独立请求 ACK。接收方重新校验本地目录和请求标识，失败时不修改输出。

在同一 WCP 所属任务内调用 will_wcp_tx_reserve，直接填充返回的可写缓冲区。随后调用 will_wcp_tx_submit，提交失败或放弃时调用 will_wcp_tx_release。提交成功后禁止继续使用该指针。不要跨轮询保存借用指针。截止时间为本地单调毫秒绝对值，0 沿用默认预算。复制接口继续允许调用方在返回后复用原缓冲区。


## 请求截止时间

地址请求与 RPC 使用本机单调时钟的绝对毫秒截止时间。服务和发送队列共用该值。适配器按 `will_wcp_advance`、接收、`will_runtime_update`、`will_wcp_flush` 的顺序驱动。尚未发送的请求在到期时移出队列。已发出的请求即使本地超时，远端仍可能完成操作，调用方应查询原请求结果或同步后的目录。

### 批量只读请求（v6）

`WILL_WCP_MEM_FETCH_BATCH`（42）为 P0 可靠单帧：数量字节（2–3），每项为 4 字节独立请求 ID 加原 35 字节 FETCH 请求头，头部事务号为首项 ID，最多 118 B。每项响应独立使用原 MEM_FETCH_RESULT 和自己的 ID。收端先核对完整批格式和描述符容量，再整体受理；实际读取复核每项启动代次、视图、所有权与范围。调用方保留每项自己的截止时间和缓冲，不因一项超时取消其余项目。无需新增数据缓存或改变页写入语义。

## v8 协调者迁出

普通 256 页内存池中，目标节点先在对应页预留未发布的空间，再将 20 B ADDR_REQ 的偏移 11 置为 `WILL_ADDR_MOVE | 0x80`。其他操作禁止设置高位。重复请求还要比较该位。无预留的申请沿用原流程。

协调者必须是当前所有者，申请方必须是新所有者。协调者校验 CAS、冻结源，并向目标发送可靠的 P1 消息 `WILL_WCP_MOVE_PREPARED`。载荷依次包含原 27 B PREPARE、原 20 B MOVE_DATA 头和 1 至 4096 B 完整数据。两个部分共用 WCP 事务号和同一个重组槽。目标不再单独接收 PREPARE，其他投票者仍按原协议接收。发送前检查协商的消息上限。单页 4096 B 加头共 4143 B，在 1470 B 安全紧凑模式下仍为 3 片。

目标先核对来源、主节点代次、视图、活跃请求号、截止时间、页、分配代次、所有权版本和长度，再沿用事务序号屏障和 PREPARE 校验。接收成功后预留空间交给事务，后续按原流程验证偏移、CRC 并报告 READY。VOTE 和 READY 都不可缺少。传输 ACK 不授予写权限。投票前请求失效可以释放未接管的预留，迟到报文无法借用新请求的预留。事务接管后，调用超时不会解除冻结或发布数据，须等正式决议或恢复视图。

安全紧凑模式下，自适应重传对同一窗口内最多六片的消息，在新片首次提交时将仍等待首次确认的早期片计时延至本次 RTO。已到期的片、缺口快速重传和重发片不延后。原始业务期限、1500 ms 总预算和固定重试模式不变。`fragment_retries` 统计多片消息的重试，包含其中的快速重试。`busy_windows` 独立统计接收端的零位图通知。

## 4 KiB 稀疏整页扩展（按组启用）

WCP v8 外层帧、认证和事务身份保持原样。MOVE_DATA 以及 MOVE_PREPARED 内嵌的 MOVE_DATA 可使用保留偏移 `0xffffffff` 表示一个完整的 4096 B 稀疏对象。PREPARE 中的对象大小仍为 4096 B。扩展不支持旧接收端，没有自动能力协商，发送默认关闭。启用前整组升级并确认相关节点使用普通内存后端。

- 载荷起始 8 B 为位图。块 i 对应字节 i/8 中从最低位起的第 i%8 位。置位块按编号升序各附带 64 B 原始字节，未置位块全部置零。载荷长度必须等于 8 + 64 × 置位数且小于 4096 B。20 B 头内的 CRC-32 覆盖还原后的完整对象。
- 发送时按实际单帧容量、分片步长和合并头计算，只有减少分片才用扩展。编码直接写入 WCP 预留缓冲。其他批次仍使用普通偏移。
- 接收端检查会话、源、目标、对象大小、长度及暂存进度，在未发布的暂存区重建和校验。重复整页仅比对，内容不一致时拒绝。禁止与部分进度拼接。READY 和 COMMIT 的先后顺序保持不变。

### Optional compact feedback carrier (v8, opt-in)

The existing secure extended JOIN offer uses the high bit of the low
16-bit frame-limit field (0x8000) as a feedback-carrier capability. Legacy
v8 receivers still recognize the original extended offer and reply with
their ordinary two-byte limit. A capable receiver echoes the capability
in that reply only for an opted-in authenticated offer; mask it off
before interpreting the original frame limit. Negotiation is per peer and
boot epoch and is cleared on disconnection. Both secure compact peers
must opt in; the base v8 framing and version remain unchanged.

The compact flags byte bit 0x10 indicates an authenticated footer on a
reliable single-frame application carrier. The canonical HMAC includes
this flag, the full two boot epochs and the entire footer. The trailer's
last byte is ACK count 1..5, preceded by that many (lane:uint8,
acknowledged wire sequence:uint32 LE) tuples (5 bytes apiece), or 0x81,
preceded by lane:uint8 / sequence:uint32 LE / nonzero received bitmap:uint64
LE (13 bytes). Reject an invalid flag, malformed footer, repeated ACK tuple,
zero sequence, invalid lane, zero WINDOW or unsupported peer before
applying any feedback or invoking the business handler. Strip the footer
after verification; feed its items through the existing ACK/WINDOW
matching, sent-mask and replay-independent idempotence checks before
handling the original carrier. The carrier's own reliable sequence and
business transaction remain unchanged. Retrying the carrier retains the
same footer; duplicate feedback cannot acknowledge a new wire sequence
and duplicate business delivery follows existing replay handling.

Only attach to a reliable single-frame non-P0 application message for the
same peer/epoch if the *entire* footer fits the negotiated original frame
limit. Never increase fragment count, change stride, or consume a second
frame. ACK batch entries are consumed only when the carrier is submitted
successfully. NACK, CANCEL, zero-credit WINDOW, other queued control
and P0 retain their ordinary path. Fresh accepted CODE_DATA terminal ACK
may wait at most two ms from actual enqueue, using the transport monotonic
deadline clock rather than a stale pre-receive poll time, when alone and
with no scheduled application; a
queued fitting carrier can be attempted immediately. On no capacity or
other work, use ordinary independent feedback, and on carrier loss use
the cached footer on retry (duplicate original data still triggers
the existing independent ACK path). A transport credit stall still
bounds when any physical transmission can occur. This deliberately
does not nest arbitrary control transactions or change fragmented data
frames; making a full fragment longer would defeat the optimization.

Enable the optional build profile config/profiles/wcp-piggyback.defaults
or the runtime will_wcp_config_t.piggyback flag; default is off. WCP stats
piggyback_tx counts newly consumed *control queue entries*, not arbitrary
ACK tuples or rounds; piggyback_reused counts retries, piggyback_rx counts
authenticated attachments accepted, piggyback_fallback counts held ACKs
submitted independently. ACK/WINDOW item counters distinguish already
batched control entries. Do not interpret saved queued feedback as equal
numbers of saved RPC transactions.

WCODE integration boundary: the owner callback can queue the next CODE_REQ
before returning from the current response only if the application has
already reserved its distinct destination and bound the full plan, page
digest, epoch and deadline. The existing blocking loader uses one
page_request_t with exclusive destination until finish, and the Flash
stream's second buffer is reused only after the loader finishes the
current write/DMA and copies the next chunk. The first download also
deliberately finishes before erase; do not auto-launch the next flash
pull there. A future opt-in stream API should accept explicit pre-issued
buffer credits (offset, length, destination, generation), retain at most
one outstanding RPC, and require consume/release acknowledgment from the
loader before reissuing a credit. Abort/drain all accepted credits before
returning on IO, SHA, timeout, epoch or cancellation error. No Flash
pipeline sequencing is changed by this feedback-only patch.

Host WCODE coverage exercises the existing owner callback API with a
caller-owned full-page RAM destination, validates the entire digest, then
repeats with the first feedback carrier dropped. This demonstrates a safe
owner-chain opportunity without relaxing the production loader's buffers.
Dual-C61 evidence is narrower: useful carriers occurred in WDSM ownership
migration; the current WCODE blocking-loader path did not attach its
terminal ACKs within the conservative hold and returned to standalone
feedback. Leave the feature disabled by default.

## 页交接广播 WB v1

仅支持 PAGE_LEASE 和 P2P_TAKEN，独立于 v8 单播。按小端序编码，24 B 公共头依次为 WB、格式版本、消息类型、发送方 ID、接收方数量、2 B 业务长度、4 B 广播序号、4 B 事务号和 8 B 发送方启动代次。公共载荷后按接收方追加 1 B ID 和 16 B 标签。网络层按发送方 MAC 及已建立会话核验身份，使用双方配对密钥对公共头、载荷、接收方 ID 和本机补入的 8 B 接收方启动代次计算 HMAC。广播序号在发送方启动代次内严格递增，重复或乱序帧不分派。

八个接收方时，60 B 心跳为 220 B，32 B TAKEN 为 192 B。ESP-NOW 广播不加密，广播只含元数据，页内容走加密单播。广播无逐节点 ACK，丢失后用单播 P2P_TAKEN_QUERY 查询原事务，可靠单播 TAKEN 回答。[交接状态和故障处理](../peer-page-custody.md)。
