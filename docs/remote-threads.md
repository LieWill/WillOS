# 远端线程：按函数指针卸载，按值或引用 join

`will_pthread_create/join/cancel/release` 是 WillOS 的任务接口，不替换 libc pthread，也不把调用方的栈、TLS、函数指针或返回指针搬到另一块板上。默认关闭：只在应用配置了 `will_runtime_config_t.offload` 时启用，不改变已有 v1 调用、持久化、PHY 或页几何。

## 应用怎么用

1. 用 `tools/willpack/pages.py spec.json out [--provider-c 1]` 打包受信任 RV32 代码；各节点安装同一份 `pages.c`。它同时生成 `will_pages` 和 `will_pages_catalog`，后者按**最终链接页**而非输入对象 ID 描述依赖，并带整个已链接部署的构建标识。函数版本和容纳它的页版本无需相等。Provider 另编入其镜像并设置 `images/image_count`。热更新不得原地改写正在执行或被固定的页。
2. 在应用的 `will_app_runtime_configure` 中设置 `config->catalog=&will_pages_catalog`、`config->pages=&will_pages` 和 `config->offload=&registry`。所有绑定为不可变静态表，函数 ID 升序、key 唯一。只发起任务的节点可设 `serve=false`。应用自己分配非零 schema ID，变更参数/返回布局时更新。运行代码是登记过的受信任固件/页，不是通用 ELF 注入或用户态沙箱。
3. `paged=false` 时，执行节点运行本地安装的同 ABI 函数；`paged=true` 时，本地 key 只是名字，执行节点**只调用校验后映射的入口**。显式页配置见下文。共享信道上不要给每次 join 建一条新的连接。

按值的最小例子（双方注册同一 ID、版本、schema；两个进程内 key 的地址可以不同）：

```c
#include "willos/runtime/pthread.h"
#include "willos/common/endian.h"

static will_status_t twice(will_sched_control_t *control,
                           const will_dthread_args_t *a, will_dthread_value_t *v) {
    if (!will_sched_checkpoint(control)) return WILL_ERR_CANCELLED;
    if (a->count != 4) return WILL_ERR_INVALID;
    v->kind = WILL_DTHREAD_VALUE;
    v->count = 4;
    will_write_le(v->bytes, 2u * (uint32_t)will_read_le(a->bytes, 4), 4);
    return WILL_OK;
}
static const will_dthread_binding_t bindings[] = {
    {.id=100, .version=1, .schema=1, .returns=WILL_DTHREAD_VALUE, .key=twice,
     .paged=false, .resources={.stack_bytes=4096, .max_load_permille=1000}}
};
static const will_dthread_registry_t registry = {
    .bindings=bindings, .count=1, .serve=true
};

/* These objects live in application state, not inside the network callback. */
will_pthread_t job = {0};
will_dthread_outcome_t outcome;
uint8_t arg[4];
/* In an independent application task: */
will_write_le(arg, 21, 4);
will_status_t rc = will_pthread_create(rt, &job, 2, 0, twice, arg, sizeof arg, 1000);
if (rc == WILL_OK || (rc == WILL_ERR_TIMEOUT && job.handle.request)) {
    rc = will_pthread_join(rt, &job, &outcome, 2000);
    if (rc == WILL_OK && outcome.terminal == WILL_DTHREAD_SUCCESS &&
        outcome.value.kind == WILL_DTHREAD_VALUE && outcome.value.count == 4) {
        uint32_t answer = (uint32_t)will_read_le(outcome.value.bytes, 4); /* 42 */
        (void)answer;
    }
}
/* A timed-out join keeps job for a later retry. A confirmed join caches the
   result and tries FORGET. If !job.released, retry will_pthread_release(). */
```

上下行参数/结果是按 schema 显式编码的字节（均可为空；上限各 128 B）。小结构体逐字段指定宽度和字节序，不拷贝原生指针、填充或含指针的结构体。若跨板汇编/编译分页函数，上述入口 ABI 是三个**本地**参数：worker 的控制块、只读参数帧、结果槽，返回 `will_status_t`。这三根指针只在执行节点的调用栈上使用。不能保留它们、在函数返回后使用，或让分页函数返回可执行地址。

**按引用**：将 binding 的 `returns` 设为 `WILL_DTHREAD_REF`，worker 只填写 `v->ref=(will_mem_ref_t){address,generation}` 及 `v->count=N`。(N=0) 返回引用；(1..128) 随结果返回对象前 N 字节的**只读快照**。两种情况均由执行节点的 owner 调用 `will_mem_read` 验证当前本地可读、代次与页范围；快照不是直接信任 worker 传来的任意字节。过期、已释放、冻结、被锁定、非本节点持有或越界的页不会作为成功结果发布。快照是**收集终态时**的拷贝，此后 REAP 不会重读或改写它。读取随附数据不用再发 fetch/acquire；需要修改页时仍必须走 WDSM 的 `will_mem_acquire`（通过 owner 投递）。这不是所有权捎带：单个返回包不足以冻结两端并确认移交。

## 缺页路径与模块边界

| 模块 | 责任与禁止事项 |
|---|---|
| `will_dthread` | key 在注册表中精确匹配；核对导出、页 ID/偏移、函数和页版本、ABI、schema、SHA-256、布局及构建标识；维护有界任务、通知、重放和终态。不调度网络、不把收到的整数转成 PC。 |
| `will_runtime` | 独立应用任务通过 `will_runtime_post` 投递操作。Owner 校验成员及双方 boot epoch，发送异步 RPC、收集终态；不执行应用函数，也不在网络循环等待页或 join。 |
| `will_wcode` | 按 manifest 解析逻辑地址，校验真实页、映射和 pin；显式桩在 worker 首次调用时固定声明的依赖闭包。热页不重复下载；校验、pin 或映射失败则不进入函数。 |
| `will_wdsm` | 分配代次、可读性、快照和唯一写权的唯一依据。过期结果中的引用不赋予现在的页任何权限。 |
| `will_mmu` / `will_port` | 保持原有 C61 平台、Flash、映射和 PMA 边界；不负责 RPC 或阻塞重试。没有给未知异常新增全局处理器。 |

**可选回退：软件缺页桩。** 对于分页 binding，worker 需要至少 16 KiB 内部栈。部署时先按 [显式 WCODE 映射](wcode/mmu16.md) 创建持久存活的 `will_port_store_t`、`will_code_backend_t`（`will_wcode_flash_explicit_backend`）以及 `will_wcode_open(&will_pages,backend)`；若此节点本身是 Provider，按生成物先注册本地 XIP 源。在 owner 任务、尚无运行中的分页线程时绑定：

```c
const will_wcode_loader_config_t loader = {
    .pull=will_runtime_page_pull, .planner=will_runtime_page_pull_plan, .ctx=rt
};
will_status_t rc = will_offload_set_space(will_runtime_offload(rt), space, &loader);
```

空间和 manifest 必须相同；此后只允许该服务的一个 worker 操作该映射空间。页在**首次调用**时拉取，静态依赖预先固定至函数返回，不是指令粒度的透明陷阱。部署需预留不冲突的可执行窗口及正确页几何。依赖多于可固定映射数或页处于并发执行会返回明确失败，不在不安全状态尝试任意 PC。停止时先让应用任务与 worker 退出、解除绑定，再关闭空间。不要在运行中的网络回调打开 Flash、共用活跃 trap 的 VA，或在不同任务里直接操作该 space。

**正式 C61 默认：16 KiB 受控硬件异常（64 KiB 可回退）。** 仅专用 C61 `CONFIG_WILL_CODE_FAULT` 构建（共享 trap 配置使用仓库匹配的 SDK 补丁）。正式 `app_main` 在部署注册 manifest 后、owner 循环开始前用同一 manifest 自动初始化 loader，并把服务端 registry 切到 `controlled_fault=true`；没有 manifest 时跳过。自定义 `will_runtime_open` 应用仍需在初始化任务中自行调用 `will_wcode_start_configured` 并将 registry 的 `controlled_fault=true`。不再绑定上面的显式空间。硬件异常只在登记的 worker、有效中断/栈状态、正确异常种类及受控窗口内保存现场并改写返回点。离开异常上下文后，worker 的 trampoline 才通过独立网络 owner 拉取、校验、映射；成功后恢复原 PC，失败则结束本次作用域。**不在 ISR 等网络，不在不确定是否已经执行后改走另一条路径重跑。** 16 KiB 共享 trap 见 [16 KiB 硬件缺页](wcode/mmu16.md)；它以真实 `mcause=2`（保护页非法指令）恢复，而非 `mcause=1`。显式软件桩可通过独立回退 profile 使用；16 KiB 的 PMA/无 trap 取指访问异常路径仍由 CMake 拒绝。不支持任意线程、未受信代码、逃逸代码指针或不声明的动态调用。

## 通信与生命周期

- 复用 WCP 的 `TASK_CREATE/TASK_RESULT` 和 `TASK_NOTIFY`，只把 dthread body 的版本升为 2；无新 WCP 帧类型。原 v1 的 14 B 请求头、32 B 回复及 10 B 通知均保持原格式。v2 被旧节点拒绝时不降级到裸指针或 v1 执行。
- 每个 v2 请求绑定调用节点/本次启动 epoch、目标节点/启动 epoch、非零请求号。CREATE 采用 24 B 公共头，加 100 B 代码身份和实际参数字节；RPC 外层承载函数 ID/函数版本。结果头 32 B；按值加 N B，按引用加 12 B 引用和 N B 可选快照。所有整数小端，帧长度、保留位、状态和类型组合严格检查。
- 同 boot、同请求及相同描述/参数的 CREATE 不重复执行；即使在 64 个请求号的窗口内乱序到达，也能识别。已经启动的 job 可按完整 key 查询；退休请求绝不重开。每个服务最多留 4 个未确认的结果/任务；达到上限向新任务返回 NO_SPACE。watermark 和非持久结果均有 boot 边界：运行时重启必须使用**新 boot epoch**。
- NOTIFY 是经过来源、epoch、请求号和结果类型校验的可丢失提示。REAP 对已结束、未确认的任务反复返回**同一结果**，包括通知或第一次 REAP 回复丢失、其他任务已经回收的情况。收到结果后 FORGET 才释放接收记录，重试 FORGET 幂等。8 项通知监视缓存被挤出不影响 REAP。预先安排阻塞 join 不依靠单个通知成功。 经过认证并完整解码的 CREATE 终态可在调用侧缓存；普通 join 先用同一身份的 NOTIFY 作为有界等待事件，再通过 REAP 取得权威结果，提示丢失时按慢兜底查询。结果复制给应用后才提交独立的 best-effort FORGET，join 不等待该 RPC；应用需确认回收时显式调用可重复的 release。worker 终态发布后会唤醒 owner，原周期截止仍作兜底。
- 明确区分远端 SUCCESS / CANCELLED / FAILED 与调用侧 UNKNOWN。CANCEL 是协作式请求，不抢占一个不检查 checkpoint 的线程，也不撤销已发生的副作用。超时不能证明远端没执行：保留 handle，重试相同事务；不自动重发到另一启动代次。单一应用任务拥有一个本地 handle；跨任务传递需调用方同步。已成功 join 后再次 join 使用本地结果，不再次执行。
- `expected_worker_epoch=0` 在 owner 上解析首个已同步的存活实例；传入已知非零值可在节点离线时准备。create 在预算内由独立应用任务等待重连；超时**不会留下无限期的后台执行指令**。若 `job.handle.request != 0`，应用稍后 join 会重试同一 CREATE；若还没有分配 handle，则尚未发出 CREATE。原目标重启必须由应用决定是否发起新工作，不能自动重复可能有副作用的业务。
- 此版本不提供掉电持久作业队列、无响应节点抢占、实时性能承诺或分布式虚拟内存写权限快递。云端交叉编译/主机模拟不能替代双板 RF 实测和硬件异常恢复验证。

回归：在 ESP-IDF 工具链已激活的环境，用仓库标准 CMake 主机套件启用 `-DWILL_TEST_NINE=ON`；`ctest -R offload` 可单跑本功能。覆盖真实打包器（16/64 KiB、分组和跨页依赖）、独立 worker 冷拉-验证-执行及热调用、读快照与写权、0/128/129 B 边界、丢 CREATE/NOTIFY/REAP、乱序与重放、boot 更新、取消、超时与关闭。
