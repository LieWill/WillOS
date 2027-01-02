#pragma once
#include <stdbool.h>
#include <stdint.h>
/* Optional bounded flow diagnostics. All timestamps are one MCU's monotonic
 * microseconds modulo 2^32; arm for short windows and never subtract clocks
 * from different devices. Plane/type-specific IDs are described below. */
typedef enum {
 WFT_FAULT_ENTER=1,WFT_FAULT_QUEUE,WFT_FAULT_DISPATCH,WFT_FAULT_JOIN,
 WFT_FAULT_READY,WFT_FAULT_RESUME,
 WFT_TX_QUEUE,WFT_TX_SUBMIT,WFT_TX_REJECT,WFT_TX_CB,
 WFT_RX_CALLBACK,WFT_RX_DISPATCH,WFT_ACK_MATCH,WFT_RETRY,
 WFT_PAGE_REQUEST,WFT_PAGE_PUBLISH,WFT_TX_FINISH,WFT_BUNDLE_CHILD,
 WFT_CODE_ENTER,WFT_CODE_QUEUE,WFT_CODE_READY,WFT_CODE_RESUME,
 WFT_BUNDLE_TX,WFT_BUNDLE_RX,WFT_RX_AUTH,
 WFT_FAULT_NOTIFY,WFT_FAULT_SCHEDULE,WFT_FAULT_PMA_RESTORE,WFT_FAULT_WORKER,
 WFT_TX_DRIVER_ENQUEUE,WFT_BUNDLE_SKIP
} will_ft_kind_t;
/* id = local fault id or business transaction. seq = wire reliable sequence,
 * page id (fault/page events) or local send ticket (TX_QUEUE). aux = status,
 * generation, count/length or related fault id, depending on event. Peer and
 * frame type identify the wire namespace; callers also record boot identity
 * and test role outside the trace. flags = fragment or hook-specific detail.
 * TX_CB is aggregate pending/status only; driver credits are interchangeable,
 * not proof of which ticket completed. No pointer/payload/secret is stored. */
typedef struct {
 uint32_t us,id,seq,aux;
 uint8_t event,type,peer,flags;
} will_ft_event_t;
_Static_assert(sizeof(will_ft_event_t)==20,"bounded trace record");
typedef struct {
 const will_ft_event_t *records;
 uint32_t count,dropped;
} will_ft_view_t;
/* Arm/stop/view from a single application/controller task with the scope or
 * workload quiescent at boundaries. Caller owns stable buffers until stopped
 * and all views consumed. task may use PSRAM; fault MUST be internal DRAM on
 * ESP, and requires the IRAM timer. Zero capacity disables a ring. A failed
 * stop indicates a recording was in progress; retry before reading. */
bool will_ft_arm(will_ft_event_t *task,uint32_t task_cap,
                 will_ft_event_t *fault,uint32_t fault_cap);
bool will_ft_stop(void);
bool will_ft_view(bool fault,will_ft_view_t *out);
bool will_ft_enabled(void);
uint32_t will_ft_epoch(void); /* zero when off, otherwise trace-window identity */
uint32_t will_ft_time(void); /* local clock, IRAM on supported ESP config */
uint32_t will_ft_next_fault(void); /* nonzero local identity while armed */
void will_ft_record(uint32_t epoch,bool fault,bool stamped,uint32_t us,uint8_t event,
                    uint8_t type,uint8_t peer,uint8_t flags,uint32_t id,
                    uint32_t seq,uint32_t aux);
enum { WILL_FT_CPU_TASKS=32, WILL_FT_CPU_NAME=16 };
typedef struct {
 uint32_t id;
 char name[WILL_FT_CPU_NAME];
 uint64_t runtime_us;
} will_ft_cpu_task_t;
typedef struct {
 uint64_t total_us,idle_us,other_us;
 uint32_t count;
 bool complete;
 will_ft_cpu_task_t tasks[WILL_FT_CPU_TASKS];
} will_ft_cpu_snapshot_t;
/* FreeRTOS real scheduler accounting, not inferred elapsed time. With 64-bit
 * ESP timer stats configured on a single core, capture all tasks atomically
 * with scheduling paused briefly. Application context only, outside measured
 * hot paths, never in a trap or an owner callback. False/incomplete when
 * capacity or config not supported. 'other' is unaccounted cumulative clock
 * vs listed tasks (including deleted/currently running); do not relabel it
 * as idle. Compare snapshots from one boot by task ID. */
bool will_ft_cpu_sample(will_ft_cpu_snapshot_t *out);
#ifdef WILL_FLOW_TRACE
#define WFT_EVENT(e,t,p,f,i,s,a) do { \
 uint32_t ft_epoch_=will_ft_epoch(); \
 if(ft_epoch_)will_ft_record(ft_epoch_,false,false,0,(e),(t),(p),(f),(i),(s),(a)); \
} while(0)
#define WFT_AT(e,t,p,f,i,s,a,u) do { \
 uint32_t ft_epoch_=will_ft_epoch(); \
 if(ft_epoch_)will_ft_record(ft_epoch_,false,true,(u),(e),(t),(p),(f),(i),(s),(a)); \
} while(0)
#define WFT_FAULT(e,t,p,f,i,s,a) do { \
 uint32_t ft_epoch_=will_ft_epoch(); \
 if(ft_epoch_)will_ft_record(ft_epoch_,true,false,0,(e),(t),(p),(f),(i),(s),(a)); \
} while(0)
#else
#define WFT_EVENT(e,t,p,f,i,s,a) ((void)0)
#define WFT_AT(e,t,p,f,i,s,a,u) ((void)0)
#define WFT_FAULT(e,t,p,f,i,s,a) ((void)0)
#endif
