#include "runtime_probe.h"
#include "willos/wcode/wcp_adapter.h"
#include "willos/rpc/wcp_rpc.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(CONFIG_WILL_TEST_WCP_RELIABILITY_POLICY) || defined(CONFIG_WILL_TEST_WCP_ADAPTIVE_FEEDBACK)
#define WILL_POLICY_FIXED24 1
#endif
#if defined(CONFIG_WILL_TEST_WCP_PHY_POLICY) || defined(WILL_POLICY_FIXED24)
#define WILL_POLICY_STRICT_BARRIER 1
#endif

/* Standalone encrypted WCP+RPC service. No will_runtime, WDSM allocation,
 * WCODE Flash install, or transaction journal. app_main reserves the normal
 * persistent boot epoch once; measured phases use only immutable RAM data.
 * PAGE_COMMIT is a test-only four-byte application echo at real P0 priority,
 * not an ownership commit. PAGE_REQ serves a checked immutable 4 KiB range.
 * CODE_REQ/DATA use the actual validated WCODE manifest/adapter. */
enum { SAMPLES=CONFIG_WILL_TEST_WCP_POLICY_SAMPLES,
       PAIRS=CONFIG_WILL_TEST_WCP_POLICY_PAIRS,
       FEATURES=2
#ifdef CONFIG_WILL_TEST_WCP_ADAPTIVE_FEEDBACK
       +1
#ifdef CONFIG_WILL_TEST_WCP_ADAPTIVE_COMBO
       +1
#endif
#elif defined(CONFIG_WILL_TEST_WCP_PHY_POLICY)
#ifdef CONFIG_WILL_TEST_WCP_PHY_LEASE
       +1
#endif
#elif defined(CONFIG_WILL_TEST_WCP_RELIABILITY_POLICY)
#ifdef CONFIG_WILL_TEST_WCP_RELIABILITY_WAKE
       +1
#endif
#else
#ifdef CONFIG_WILL_TEST_WCP_POLICY_GUARD
       +1
#endif
#ifdef CONFIG_WILL_TEST_WCP_POLICY_WAKE
       +1
#endif
#endif
       , PHASES=PAIRS*FEATURES*4,
       CLEAN_PAGES=10,CLEAN_CODES=5,
       MAX_BULK=SAMPLES+32,
       MAX_RECORDS=PHASES*(SAMPLES+MAX_BULK),
       OBJ_SYNC=0x57435031u, OBJ_ECHO=0x57435032u, OBJ_PAGE=0x57435033u,
       OP_P0=1,OP_PAGE=2,OP_CODE=3,
       ACT_START=1,ACT_END=2,ACT_STOP=3,ACT_ARM=4,ACT_RETRY_START=5,ACT_RETRY_ARM=6,ACT_RETRY_END=7 };
typedef struct { unsigned feature, candidate, mixed, pair; } phase_cfg_t;
typedef struct {
    uint32_t phase, seq, us, bytes, rounds, data_frames;
    uint16_t op, status;
} op_record_t;
typedef struct {
    will_wcp_stats_t net;
    will_wcp_trace_t trace;
    will_wcp_espnow_diag_t driver;
    uint64_t at_us;
    uint32_t min_internal, largest_internal, min_psram;
    will_wcp_pressure_t pressure;
#ifdef WILL_POLICY_STRICT_BARRIER
    will_wcp_peer_limits_t limits;
#endif
#ifdef CONFIG_WILL_TEST_WCP_ADAPTIVE_FEEDBACK
    uint16_t class_rto[3];
#endif
} snapshot_t;
typedef struct {
    snapshot_t start, idle, complete, drained;
    unsigned requests, responses, valid;
    unsigned p0, page, code, failures;
    unsigned boundary_retries;
#ifdef CONFIG_WILL_TEST_WCP_ADAPTIVE_FEEDBACK
    unsigned warmup_ops,warmup_rounds,warmup_requests,warmup_responses;
#endif
} phase_record_t;
typedef enum { JOINING, START_WAIT, SETTLE, WARMUP, ARM_WAIT, ARM_SETTLE, IDLE_TEST, LOAD, DRAIN, END_WAIT,
               STOP_WAIT, STOP_DRAIN, FINISHED, FAILED } phase_state_t;
typedef struct {
    uint8_t id, peer;
    will_wcp_t *net;
    will_wcp_rpc_t *rpc;
    will_wcode_wcp_t *code_service;
    will_wcp_trace_t trace;
    will_code_page_t image;
    will_code_manifest_t manifest;
    will_wcode_blob_t blob;
    uint8_t *image_bytes, *received;
    phase_record_t *phase;
    op_record_t *records;
    unsigned count, overflow;
    phase_state_t state;
    unsigned phase_index, active_provider;
    unsigned provider_next, provider_pending_stop;
    unsigned p0, pages, codes;
    bool p0_pending, bulk_pending, sync_pending, bulk_kind_code;
#ifdef CONFIG_WILL_TEST_WCP_ADAPTIVE_FEEDBACK
    bool warmup,warmup_done;
#endif
    unsigned bulk_offset, bulk_batch, bulk_rounds, bulk_rx_frames;
    will_code_pull_plan_t plan;
    uint64_t phase_deadline, stage_since, p0_at, bulk_at, sync_at;
    uint32_t p0_seq;
    unsigned failures, provider_requests, provider_responses;
    bool provider_active;
    int terminal_reason;
} probe_t;
static const uint8_t code_sha[32]={0xbf, 0x60, 0x7c, 0x3e, 0xe0, 0x1e, 0x4b, 0x10, 0x4d, 0x3d, 0x30, 0x55, 0x25, 0x90, 0x6d, 0x80, 0x55, 0x3e, 0x69, 0x6f, 0xa6, 0xca, 0x43, 0xeb, 0xec, 0x1f, 0x2c, 0x97, 0xf2, 0x88, 0x2c, 0x80};
static uint64_t now_us(void) { return (uint64_t)esp_timer_get_time(); }
static uint8_t page_byte(unsigned i) { return (uint8_t)(i*31u+17u); }
static uint32_t elapsed_us(uint64_t t) {
    uint64_t v=now_us()-t; return v>UINT32_MAX?UINT32_MAX:(uint32_t)v;
}
static phase_cfg_t config(unsigned n) {
    unsigned trial=n/4, within=n%4, index=trial%FEATURES;
    phase_cfg_t c={.pair=trial/FEATURES,.feature=index+1,.mixed=within/2};
    c.candidate=(within%2)^((c.pair+c.mixed)&1u);
#ifdef WILL_POLICY_FIXED24
#ifdef CONFIG_WILL_TEST_WCP_ADAPTIVE_FEEDBACK
    c.feature=index+11;
#else
    c.feature=index+8;
#endif
    /* Deterministic random AB/BA selection shared by both peers. Adjacent
     * pairs counterbalance; pair group seed independent by feature/load. */
    unsigned h=0x6a09e667u^(c.feature*0x9e3779b9u)^(c.mixed*0x85ebca6bu)^(c.pair/2u);
    h^=h>>16;h*=0x7feb352du;h^=h>>15;h*=0x846ca68bu;h^=h>>16;
    c.candidate=within%2 ^ (h&1u) ^ (c.pair&1u);
#elif defined(CONFIG_WILL_TEST_WCP_PHY_POLICY)
    c.feature=index+5;
#elif !defined(CONFIG_WILL_TEST_WCP_POLICY_GUARD) && defined(CONFIG_WILL_TEST_WCP_POLICY_WAKE)
    if (c.feature==3) c.feature=4;
#endif
    return c;
}
static bool policy(probe_t *p,unsigned phase) {
    phase_cfg_t c=config(phase);
    bool ok=will_wcp_set_time_sync(p->net,c.candidate && c.feature==1?
                           WILL_TIME_SYNC_CONSUMER_ONLY:WILL_TIME_SYNC_LEGACY,false);
    ok=will_wcp_set_control_guard(p->net,c.candidate && c.feature==3?20:0)&&ok;
#ifdef WILL_POLICY_FIXED24
    /* Uniform data PHY for every phase including baseline. The test profile
     * retains distinct control/data rate settings solely for classification. */
    ok=will_wcp_espnow_set_phy_policy(WILL_ESPNOW_PHY_FIXED_DATA)&&ok;
    ok=will_wcp_espnow_set_coalesced_wake(c.candidate&&c.feature==10)&&ok;
    ok=will_wcp_set_feedback_grace(p->net,c.candidate&&c.feature==8?20:0)&&ok;
    ok=will_wcp_set_lane_preflight(p->net,c.candidate&&c.feature==9)&&ok;
#ifdef CONFIG_WILL_TEST_WCP_ADAPTIVE_FEEDBACK
    ok=will_wcp_set_multi_rto(p->net,c.candidate&&(c.feature==11||c.feature==14))&&ok;
    ok=will_wcp_set_feedback_priority(p->net,c.candidate&&(c.feature==12||c.feature==14))&&ok;
    ok=will_wcp_set_credit_wait(p->net,c.candidate&&(c.feature==13||c.feature==14))&&ok;
#endif
#elif defined(CONFIG_WILL_TEST_WCP_PHY_POLICY)
    /* Every baseline and non-PHY setting is the original layered profile.
     * PHY mode only changes rate selection; no old time/guard/plan candidate. */
    will_wcp_espnow_phy_policy_t selected=WILL_ESPNOW_PHY_PROFILE;
    if(c.candidate) {
        selected=c.feature==5?WILL_ESPNOW_PHY_FIXED_CONTROL:
                 c.feature==6?WILL_ESPNOW_PHY_FIXED_DATA:WILL_ESPNOW_PHY_BUSY_LEASE;
    }
    ok=will_wcp_espnow_set_phy_policy(selected)&&ok;
    ok=will_wcp_espnow_set_coalesced_wake(false)&&ok;
#elif defined(CONFIG_WILL_TEST_WCP_POLICY_WAKE)
    ok=will_wcp_espnow_set_coalesced_wake(c.candidate && c.feature==4)&&ok;
#endif
    return ok;
}
static void snap(probe_t *p,snapshot_t *s) {
    will_wcp_stats(p->net,&s->net);
    s->trace=p->trace;
    will_wcp_espnow_diag_sample(&s->driver);
    s->at_us=now_us();
    s->min_internal=heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT);
    s->largest_internal=heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT);
    s->min_psram=heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM);
    will_wcp_pressure_sample(p->net,&s->pressure);
#ifdef WILL_POLICY_STRICT_BARRIER
    will_wcp_peer_limits(p->net,p->peer,&s->limits);
#endif
#ifdef CONFIG_WILL_TEST_WCP_ADAPTIVE_FEEDBACK
    s->class_rto[0]=will_wcp_multi_rto(p->net,p->peer,2);
    s->class_rto[1]=will_wcp_multi_rto(p->net,p->peer,4);
    s->class_rto[2]=will_wcp_multi_rto(p->net,p->peer,7);
#endif
}
static void record(probe_t *p,unsigned op,unsigned seq,unsigned status,uint32_t us,
                   unsigned bytes,unsigned rounds,unsigned frames) {
    phase_record_t *r=&p->phase[p->phase_index];
#ifdef CONFIG_WILL_TEST_WCP_ADAPTIVE_FEEDBACK
    if(p->warmup) {
        ++r->warmup_ops;r->warmup_rounds+=rounds;
        if(status) {++p->failures;++r->failures;p->state=FAILED;p->terminal_reason=-15;}
        return; /* Outside measured operations, never pollute observed latency. */
    }
#endif
    if(status) { ++p->failures;++r->failures; }
    if(op==OP_P0) ++r->p0;
    else if(op==OP_PAGE) ++r->page;
    else ++r->code;
    if(p->count>=MAX_RECORDS) { ++p->overflow;return; }
    p->records[p->count++]=(op_record_t){p->phase_index,seq,us,bytes,rounds,frames,op,status};
}
static bool ready(void *ctx,uint8_t peer) {
    probe_t *p=ctx;will_wcp_node_status_t s;
    return p && peer==p->peer && will_wcp_node_status(p->net,peer,&s)&&s.online;
}
static bool local_drained(probe_t *p) {
    will_wcp_pressure_t s={0};
    will_wcp_pressure_sample(p->net,&s);
    bool result=s.running && !s.control_queued && !s.lane_depth[0] &&
           !s.lane_depth[1] && !s.lane_depth[2] && s.rx_free==2 && s.tx_free==24 && s.large_free==4;
#ifdef WILL_POLICY_STRICT_BARRIER
    result=result&&will_wcp_espnow_phy_idle();
#endif
    return result;
}
static will_wcp_rpc_result_t code_provider(void *ctx, will_wcp_type_t op,uint8_t peer,
    uint64_t object,uint32_t version,const uint8_t *data,size_t n,
    uint8_t *out,size_t cap,size_t *len) {
    probe_t *p=ctx;
    will_wcp_rpc_result_t rc=will_wcode_wcp_provide(p->code_service,op,peer,object,version,data,n,out,cap,len);
    if(p->provider_active) {
        ++p->provider_requests;
        if(rc==WILL_WCP_RPC_OK) ++p->provider_responses;
    }
    return rc;
}
static will_wcp_rpc_result_t page_provider(void *ctx,will_wcp_type_t op,uint8_t peer,
    uint64_t object,uint32_t version,const uint8_t *data,size_t n,
    uint8_t *out,size_t cap,size_t *len) {
    probe_t *p=ctx;
    if(!ready(p,peer)||version!=1||!data||!out||!len) return WILL_WCP_RPC_DENIED;
    if(op==WILL_WCP_PAGE_COMMIT && object==OBJ_SYNC) {
        if(p->id!=2||n!=8||cap<8) return WILL_WCP_RPC_DENIED;
        unsigned action=will_wcp_read_le(data,4),phase=will_wcp_read_le(data+4,4);
#ifdef WILL_POLICY_STRICT_BARRIER
        /* WCP dispatch calls this before queuing the current marker's reply.
         * No rate switch while old WCP tickets or SDK submissions remain.
         * RETRY is a test-control reply, not a production protocol change. */
        if(phase<PHASES&&(action==ACT_START||action==ACT_ARM||action==ACT_END)&&!local_drained(p)) {
            unsigned retry=action==ACT_START?ACT_RETRY_START:action==ACT_ARM?ACT_RETRY_ARM:ACT_RETRY_END;
            ++p->phase[phase].boundary_retries;
            will_wcp_write_le(out,retry,4);will_wcp_write_le(out+4,phase,4);*len=8;
            return WILL_WCP_RPC_OK;
        }
#endif
        if(action==ACT_START && phase==p->provider_next && phase<PHASES&&!p->provider_active) {
            if(!policy(p,phase)) return WILL_WCP_RPC_DENIED;
            p->active_provider=phase;p->provider_active=true;
            p->provider_requests=p->provider_responses=0;
#ifndef WILL_POLICY_STRICT_BARRIER
            snap(p,&p->phase[phase].start);
#endif
            p->stage_since=now_us();
#ifdef WILL_POLICY_STRICT_BARRIER
        } else if(action==ACT_ARM&&p->provider_active&&phase==p->active_provider&&
                  !p->phase[phase].start.at_us) {
            /* Both peers have changed policy and drained the START reply.
             * Adaptive family also completed identical unmeasured warmup.
             * Provider measurement includes ARM reply but no old-mode data. */
#ifdef CONFIG_WILL_TEST_WCP_ADAPTIVE_FEEDBACK
            p->phase[phase].warmup_requests=p->provider_requests;
            p->phase[phase].warmup_responses=p->provider_responses;
            p->provider_requests=p->provider_responses=0;
#endif
            snap(p,&p->phase[phase].start);
            p->stage_since=now_us();
#endif
        } else if(action==ACT_END && p->provider_active && phase==p->active_provider) {
            phase_record_t *r=&p->phase[phase];
            snap(p,&r->drained);r->complete=r->drained;
            r->requests=p->provider_requests;r->responses=p->provider_responses;
            r->valid=1;p->provider_active=false;++p->provider_next;
        } else if(action==ACT_STOP && phase==PHASES && p->provider_next==PHASES&&!p->provider_active) {
            p->provider_pending_stop=1;p->stage_since=now_us();
        } else return WILL_WCP_RPC_DENIED;
        memcpy(out,data,8);*len=8;return WILL_WCP_RPC_OK;
    }
    if(p->id!=2||!p->provider_active) return WILL_WCP_RPC_DENIED;
    ++p->provider_requests;
    if(op==WILL_WCP_PAGE_COMMIT && object==OBJ_ECHO && n==4 && cap>=4) {
        memcpy(out,data,4);*len=4;++p->provider_responses;return WILL_WCP_RPC_OK;
    }
    if(op==WILL_WCP_PAGE_REQ && object==OBJ_PAGE && n==4 &&
       will_wcp_read_le(data,4)==4096 && cap>=4096) {
        for(unsigned i=0;i<4096;++i) out[i]=page_byte(i);
        *len=4096;++p->provider_responses;return WILL_WCP_RPC_OK;
    }
    return WILL_WCP_RPC_DENIED;
}
static void abort_probe(probe_t *p,int reason) {
    p->terminal_reason=reason;p->state=FAILED;
}
static void p0_done(will_wcp_rpc_result_t rc,const uint8_t *data,size_t n,void *ctx) {
    probe_t *p=ctx;
    unsigned status=rc==WILL_WCP_RPC_OK && (n!=4||!data||
                    will_wcp_read_le(data,4)!=p->p0_seq)?WILL_WCP_RPC_CORRUPT:rc;
    record(p,OP_P0,p->p0,status,elapsed_us(p->p0_at),status?0:4,1,0);
    ++p->p0;p->p0_pending=false;
}
static void start_p0(probe_t *p) {
    uint8_t payload[4];p->p0_seq=(p->phase_index<<16)|p->p0;
    will_wcp_write_le(payload,p->p0_seq,4);
    p->p0_pending=true;p->p0_at=now_us();
    will_wcp_status_t rc=will_wcp_rpc_request(p->rpc,p->peer,WILL_WCP_PAGE_COMMIT,
        OBJ_ECHO,1,payload,sizeof(payload),3000,p0_done,p);
    if(rc!=WILL_WCP_OK) {
        record(p,OP_P0,p->p0,128u+rc,elapsed_us(p->p0_at),0,1,0);
        ++p->p0;p->p0_pending=false;
    }
}
static void page_done(will_wcp_rpc_result_t rc,const uint8_t *data,size_t n,void *ctx) {
    probe_t *p=ctx;
    if(rc==WILL_WCP_RPC_OK) {
        if(!data||n!=4096)rc=WILL_WCP_RPC_CORRUPT;
        else for(unsigned i=0;i<4096;++i) if(data[i]!=page_byte(i)){rc=WILL_WCP_RPC_CORRUPT;break;}
    }
    record(p,OP_PAGE,p->pages,rc,elapsed_us(p->bulk_at),rc?0:4096,1,0);
    ++p->pages;p->bulk_pending=false;p->bulk_kind_code=true;
}
static void start_page(probe_t *p) {
    uint8_t payload[4];will_wcp_write_le(payload,4096,4);
    p->bulk_at=now_us();p->bulk_pending=true;
    will_wcp_status_t rc=will_wcp_rpc_request(p->rpc,p->peer,WILL_WCP_PAGE_REQ,OBJ_PAGE,1,
                      payload,sizeof(payload),5000,page_done,p);
    if(rc!=WILL_WCP_OK) {
        record(p,OP_PAGE,p->pages,128u+rc,elapsed_us(p->bulk_at),0,1,0);
        ++p->pages;p->bulk_pending=false;p->bulk_kind_code=true;
    }
}
static void finish_code(probe_t *p,unsigned status) {
    unsigned frames=p->trace.rx[WILL_WCP_CODE_DATA]-p->bulk_rx_frames;
    record(p,OP_CODE,p->codes,status,elapsed_us(p->bulk_at),status?0:WILL_CODE_SIZE,p->bulk_rounds,frames);
    ++p->codes;p->bulk_offset=0;p->bulk_pending=false;p->bulk_kind_code=false;
}
static void code_done(will_wcp_rpc_result_t rc,const uint8_t *data,size_t n,void *ctx) {
    probe_t *p=ctx;p->bulk_pending=false;
    if(rc!=WILL_WCP_RPC_OK || !data || n!=p->bulk_batch ||
       n>WILL_CODE_SIZE-p->bulk_offset) {
        finish_code(p,rc==WILL_WCP_RPC_OK?WILL_WCP_RPC_CORRUPT:rc);return;
    }
    memcpy(p->received+p->bulk_offset,data,n);p->bulk_offset+=n;
    if(p->bulk_offset==WILL_CODE_SIZE) {
        bool valid=will_wcode_page_matches_digest(&p->image,p->received,WILL_CODE_SIZE);
        finish_code(p,valid?0:WILL_WCP_RPC_CORRUPT);
    }
}
static void start_code(probe_t *p,phase_cfg_t c) {
    if(!p->bulk_offset) {
        p->plan=will_wcode_wcp_page_plan(p->code_service,&p->image,c.feature==2&&c.candidate);
        p->bulk_at=now_us();p->bulk_rounds=0;
        p->bulk_rx_frames=p->trace.rx[WILL_WCP_CODE_DATA];
    }
    p->bulk_batch=will_wcode_plan_length(&p->plan,WILL_CODE_SIZE,p->bulk_offset);
    if(!p->bulk_batch) { finish_code(p,255);return; }
    ++p->bulk_rounds;p->bulk_pending=true;
    will_wcp_status_t rc=will_wcode_wcp_page_request(p->code_service,&p->image,p->bulk_offset,
                                p->bulk_batch,5000,code_done,p);
    if(rc!=WILL_WCP_OK) finish_code(p,128u+rc);
}
static void sync_done(will_wcp_rpc_result_t rc,const uint8_t *data,size_t n,void *ctx) {
    probe_t *p=ctx;p->sync_pending=false;
    if(rc!=WILL_WCP_RPC_OK||!data||n!=8) {abort_probe(p,-4);return;}
    unsigned action=will_wcp_read_le(data,4),phase=will_wcp_read_le(data+4,4);
    if(phase!=p->phase_index){abort_probe(p,-5);return;}
    p->stage_since=now_us();
#ifdef WILL_POLICY_STRICT_BARRIER
    if(phase<PHASES &&
       ((p->state==START_WAIT&&action==ACT_RETRY_START)||
        (p->state==ARM_WAIT&&action==ACT_RETRY_ARM)||
        (p->state==END_WAIT&&action==ACT_RETRY_END))) {
        if(++p->phase[phase].boundary_retries>30) {abort_probe(p,-12);return;}
        p->state=action==ACT_RETRY_START?JOINING:
                 action==ACT_RETRY_ARM?SETTLE:DRAIN;
        return;
    }
    if(p->state==ARM_WAIT&&action==ACT_ARM) {p->state=ARM_SETTLE;return;}
#endif
    if(p->state==START_WAIT&&action==ACT_START) {
        if(!policy(p,phase)){abort_probe(p,-11);return;}
        p->state=SETTLE;
    } else if(p->state==END_WAIT&&action==ACT_END) {
        p->phase[phase].valid=1;
        ++p->phase_index;p->state=JOINING;
    } else if(p->state==STOP_WAIT&&action==ACT_STOP) p->state=STOP_DRAIN;
    else abort_probe(p,-6);
}
static void sync_start(probe_t *p,unsigned action) {
    uint8_t payload[8];will_wcp_write_le(payload,action,4);
    will_wcp_write_le(payload+4,p->phase_index,4);
    p->sync_pending=true;p->sync_at=now_us();
    if(will_wcp_rpc_request(p->rpc,p->peer,WILL_WCP_PAGE_COMMIT,OBJ_SYNC,1,
          payload,sizeof(payload),5000,sync_done,p)!=WILL_WCP_OK) abort_probe(p,-7);
}
static void owner_tick(will_wcp_t *net,uint64_t now,void *ctx) {
    (void)net;probe_t *p=ctx;
    will_wcp_rpc_poll(p->rpc,now);
    uint64_t current=now_us();
    if(p->id==2) {
        /* Provider idle boundary is approximate local window; START reply may
         * be included. No cross-clock arithmetic. */
        if(p->provider_active&&p->phase[p->active_provider].start.at_us&&current-p->stage_since>=2150000 &&
           !p->phase[p->active_provider].idle.at_us)
            snap(p,&p->phase[p->active_provider].idle);
        if(p->provider_pending_stop&&current-p->stage_since>=500000&&
           (local_drained(p)||current-p->stage_since>=3000000))
            p->state=FINISHED;
        return;
    }
    if(p->state==STOP_DRAIN) {
        if(current-p->stage_since>=1000000 &&
           (local_drained(p)||current-p->stage_since>=3000000)) p->state=FINISHED;
        return;
    }
    if(p->state==FINISHED||p->state==FAILED)return;
    if(p->state==JOINING) {
        if(!ready(p,p->peer)) return;
        if(!p->phase_index&&current-p->stage_since<1000000)return;
#ifdef WILL_POLICY_STRICT_BARRIER
        if(current-p->stage_since<150000||!local_drained(p)) return;
        /* A failed START boundary must not refresh its overall deadline. */
        if(p->phase_index<PHASES&&p->phase[p->phase_index].boundary_retries&&current>p->phase_deadline) {
            abort_probe(p,-13);return;
        }
#endif
        /* Between measurement windows only; low-rate progress for the
         * operator. No synchronous UART during operation sampling. */
        if(p->phase_index) printf("will_wcp_progress,complete=%u,total=%u\n",p->phase_index,PHASES);
        else {
            will_wcp_peer_limits_t limits;
            if(will_wcp_peer_limits(p->net,p->peer,&limits))
                printf("will_wcp_progress,limits,frame=%u,stride=%u,single=%u,max=%u,secure=%u,compact=%u\n",
                       limits.frame_limit,limits.payload_stride,limits.single_payload,limits.max_message,
                       (unsigned)limits.secure,(unsigned)limits.compact);
        }
        if(p->phase_index==PHASES) {p->state=STOP_WAIT;sync_start(p,ACT_STOP);return;}
        p->p0=p->pages=p->codes=p->bulk_offset=0;
        p->p0_pending=p->bulk_pending=p->bulk_kind_code=false;
#ifdef CONFIG_WILL_TEST_WCP_ADAPTIVE_FEEDBACK
        p->warmup=p->warmup_done=false;
#endif
#ifdef WILL_POLICY_STRICT_BARRIER
        if(!p->phase[p->phase_index].boundary_retries)
#endif
            p->phase_deadline=current+UINT64_C(180000000);
        p->state=START_WAIT;sync_start(p,ACT_START);return;
    }
    if(current>p->phase_deadline && p->state!=FINISHED) {abort_probe(p,-8);return;}
    if(p->sync_pending)return;
    phase_record_t *r=&p->phase[p->phase_index];
    phase_cfg_t c=config(p->phase_index);
    if(p->state==SETTLE) {
        if(current-p->stage_since>=150000&&local_drained(p)) {
#ifdef WILL_POLICY_STRICT_BARRIER
#ifdef CONFIG_WILL_TEST_WCP_ADAPTIVE_FEEDBACK
            if(!p->warmup_done) {
                p->warmup=true;p->state=WARMUP;p->stage_since=current;return;
            }
#endif
            p->state=ARM_WAIT;sync_start(p,ACT_ARM);
#else
            snap(p,&r->start);p->stage_since=current;p->state=IDLE_TEST;
#endif
        }
#ifdef WILL_POLICY_STRICT_BARRIER
#ifdef CONFIG_WILL_TEST_WCP_ADAPTIVE_FEEDBACK
    } else if(p->state==WARMUP) {
        /* One 4KiB and one complete 64KiB request in every A/B phase,
         * before ARM. Digest validation and timeout handling are identical. */
        if(!p->bulk_pending) {
            if(!p->pages) start_page(p);
            else if(!p->codes) start_code(p,c);
            else if(local_drained(p)) {
                p->warmup=false;p->warmup_done=true;
                p->pages=p->codes=p->bulk_offset=0;p->bulk_kind_code=false;
                p->stage_since=current;p->state=SETTLE;
            }
        }
#endif
    } else if(p->state==ARM_SETTLE) {
        if(current-p->stage_since>=150000&&local_drained(p)) {
            snap(p,&r->start);p->stage_since=current;p->state=IDLE_TEST;
        }
#endif
    } else if(p->state==IDLE_TEST) {
        if(current-p->stage_since>=2000000) {snap(p,&r->idle);p->state=LOAD;}
    } else if(p->state==LOAD) {
        bool p0_finished=p->p0>=SAMPLES&&!p->p0_pending;
        /* Clean: control-only first, then isolated bulk in fixed counts.
         * Mixed: continuously alternate 4KiB and 64KiB streams while issuing
         * exactly SAMPLES P0 attempts; finish accepted bulk before end. */
        if(!p->bulk_pending && (c.mixed?((!p0_finished&&p->pages+p->codes<MAX_BULK)||p->bulk_offset):
                         (p0_finished&&(p->pages<CLEAN_PAGES||p->codes<CLEAN_CODES)))) {
            if(p->bulk_offset || (p->bulk_kind_code&&(c.mixed||p->codes<CLEAN_CODES)) ||
               (!c.mixed&&p->pages>=CLEAN_PAGES)) start_code(p,c);
            else start_page(p);
        }
        if(!p->p0_pending&&p->p0<SAMPLES) start_p0(p);
        if(c.mixed&&p->pages+p->codes>=MAX_BULK&&!p0_finished) {
            /* A sample cap cannot silently turn a saturated test into clean P0. */
            abort_probe(p,-10);return;
        }
        if(p0_finished&&!p->bulk_pending&&!p->bulk_offset&&
           (c.mixed||(p->pages>=CLEAN_PAGES&&p->codes>=CLEAN_CODES))) {
            snap(p,&r->complete);p->stage_since=current;p->state=DRAIN;
        }
    } else if(p->state==DRAIN) {
#ifdef WILL_POLICY_STRICT_BARRIER
        if(current-p->stage_since>=5000000&&!local_drained(p)) {
            abort_probe(p,-14);return;
        }
        if(current-p->stage_since>=200000&&local_drained(p)) {
#else
        if((current-p->stage_since>=200000&&local_drained(p))||
           current-p->stage_since>=2000000) {
#endif
            snap(p,&r->drained);p->state=END_WAIT;sync_start(p,ACT_END);
        }
    }
}
static void export_pause(unsigned ms) {
    fflush(stdout);
    TickType_t ticks=pdMS_TO_TICKS(ms);
    vTaskDelay(ticks?ticks:1);
}
static void dump_window(unsigned id,unsigned phase,const char *window,
                        const snapshot_t *a,const snapshot_t *b) {
    if(!a->at_us||!b->at_us)return;
#define N(k) ((unsigned long long)(b->net.k-a->net.k))
#define T(k) ((unsigned)(b->trace.k-a->trace.k))
#define D(k) ((unsigned)(b->driver.k-a->driver.k))
    printf("will_wcp_v1,window,role=%u,phase=%u,which=%s,us=%llu,tx=%llu,rx=%llu,tx_bytes=%llu,rx_bytes=%llu,"
           "retries=%llu,busy_windows=%llu,control_boosts=%llu,timeouts=%llu,rejected=%llu,tx_errors=%llu,mac_ok=%llu,mac_failed=%llu,rx_dropped=%llu,ack_items=%u,window_items=%u,time_req=%u,time_reply=%u,"
           "new_frag=%u,retried_frag=%u,fast_frag=%u,submit_busy=%u,control_full=%u,q0_ms=%llu,q1_ms=%llu,q2_ms=%llu,"
           "q0_peak_lifetime=%u,q1_peak_lifetime=%u,q2_peak_lifetime=%u,reassembly_peak_lifetime=%u,"
           "min_internal=%u,largest_internal_end=%u,min_psram=%u,owner_steps=%u,owner_idle_steps=%u,wake_requests=%u,wake_coalesced=%u,phy_drain_busy=%u,window_busy=%u,sdk_busy=%u,phy_changes=%u,"
           "can_send_blocked=%u,wake_marker_full=%u,rx_queue_full=%u,rx_pool_empty=%u,phy_drain_wait_us=%llu,"
           "tx_free_end=%u,rx_free_end=%u,large_free_end=%u,control_end=%u,p0_end=%u,p1_end=%u,p2_end=%u"
#ifdef WILL_POLICY_STRICT_BARRIER
           ",control_on_control=%u,control_on_data=%u,data_on_control=%u,data_on_data=%u,lease_reused=%u,"
           "feedback_on_data=%u,business_p0_on_data=%u,maintenance_on_data=%u,rate_changes_feedback=%u,"
           "rate_changes_business=%u,rate_changes_maintenance=%u,rate_changes_data=%u,policy_changes=%u,"
           "custom_phy_tx=%u,pending_end=%u,cb_rate6=%u,cb_rate24=%u,cb_rate_other=%u,cb_rate_unknown=%u,"
           "cb_fail6=%u,cb_fail24=%u,cb_fail_other=%u,cb_fail_unknown=%u"
#endif
           "\n",
           id,phase,window,(unsigned long long)(b->at_us-a->at_us),N(tx_frames),N(rx_frames),N(tx_bytes),N(rx_bytes),
           N(retries),N(busy_windows),N(control_boosts),N(timeouts),N(rejected),N(tx_errors),N(mac_ok),
           N(mac_failed),N(rx_dropped),T(ack_items),T(window_items),T(time_requests),T(time_replies),
           T(new_fragments),T(retried_fragments),T(fast_fragments),T(submit_busy),T(control_full),
           N(queue_wait_ms[0]),N(queue_wait_ms[1]),N(queue_wait_ms[2]),
           (unsigned)b->net.queue_peak[0],(unsigned)b->net.queue_peak[1],(unsigned)b->net.queue_peak[2],
           (unsigned)b->net.reassembly_peak,(unsigned)b->min_internal,(unsigned)b->largest_internal,(unsigned)b->min_psram,D(owner_steps),D(owner_idle_steps),D(wake_requests),
           D(wake_coalesced),D(phy_drain_busy),D(window_busy),D(sdk_busy),D(phy_changes),
           D(can_send_blocked),D(wake_marker_full),D(rx_queue_full),D(rx_pool_empty),
           (unsigned long long)(b->driver.phy_drain_wait_us-a->driver.phy_drain_wait_us),
           (unsigned)b->pressure.tx_free,(unsigned)b->pressure.rx_free,(unsigned)b->pressure.large_free,
           (unsigned)b->pressure.control_queued,(unsigned)b->pressure.lane_depth[0],
           (unsigned)b->pressure.lane_depth[1],(unsigned)b->pressure.lane_depth[2]
#ifdef WILL_POLICY_STRICT_BARRIER
           ,D(control_on_control),D(control_on_data),D(data_on_control),D(data_on_data),D(lease_reused),
           D(feedback_on_data),D(business_p0_on_data),D(maintenance_on_data),D(rate_changes_feedback),
           D(rate_changes_business),D(rate_changes_maintenance),D(rate_changes_data),D(policy_changes),
           D(custom_phy_tx),(unsigned)b->driver.pending,D(cb_rate6),D(cb_rate24),D(cb_rate_other),D(cb_rate_unknown),
           D(cb_fail6),D(cb_fail24),D(cb_fail_other),D(cb_fail_unknown)
#endif
    );
#ifdef WILL_POLICY_FIXED24
    printf("will_wcp_v1,reliability,role=%u,phase=%u,which=%s,"
           "retry_single=%u,retry_multi=%u,retry_fast=%u,retry_deadline_single=%u,retry_deadline_multi=%u,"
           "retry_multi_full_sent=%u,retry_multi_progress=%u,retry_multi_no_progress=%u,retry_submit_error=%u,"
           "retry_late_ms_total=%u,retry_late_ms_max_lifetime=%u,retry_rto_ms_total=%u,retry_rto_ms_max_lifetime=%u,"
           "feedback_grace_applied=%u,feedback_grace_ms_total=%u,"
           "rtt_samples=%u,rtt_sample_ms_total=%u,rtt_sample_ms_max_lifetime=%u,rtt_hist0=%u,rtt_hist1=%u,rtt_hist2=%u,rtt_hist3=%u,rtt_hist4=%u,rtt_hist5=%u,"
           "rto_sample_ms_total=%u,rto_sample_ms_max_lifetime=%u,rx_fragment_fresh=%u,rx_fragment_duplicate=%u,rx_replay_duplicate=%u,"
           "rx_complete_messages=%u,rx_assembly_busy=%u,feedback_generated_ack=%u,feedback_generated_window=%u,feedback_generated_nack=%u,feedback_enqueue_failed=%u,"
           "preflight_p0=%u,preflight_p1=%u,preflight_p2=%u,preflight_control=%u,"
           "feedback_ack_sent=%u,feedback_ack_wait_ms_total=%u,feedback_ack_wait_ms_max_lifetime=%u,"
           "feedback_window_sent=%u,feedback_window_wait_ms_total=%u,feedback_window_wait_ms_max_lifetime=%u\n",
           id,phase,window,T(retry_single),T(retry_multi),T(retry_fast),T(retry_deadline_single),T(retry_deadline_multi),
           T(retry_multi_full_sent),T(retry_multi_progress),T(retry_multi_no_progress),T(retry_submit_error),
           T(retry_late_ms_total),(unsigned)b->trace.retry_late_ms_max,T(retry_rto_ms_total),(unsigned)b->trace.retry_rto_ms_max,
           T(feedback_grace_applied),T(feedback_grace_ms_total),T(rtt_samples),T(rtt_sample_ms_total),(unsigned)b->trace.rtt_sample_ms_max,
           T(rtt_sample_hist[0]),T(rtt_sample_hist[1]),T(rtt_sample_hist[2]),T(rtt_sample_hist[3]),T(rtt_sample_hist[4]),T(rtt_sample_hist[5]),
           T(rto_sample_ms_total),(unsigned)b->trace.rto_sample_ms_max,T(rx_fragment_fresh),T(rx_fragment_duplicate),T(rx_replay_duplicate),
           T(rx_complete_messages),T(rx_assembly_busy),T(feedback_generated_ack),T(feedback_generated_window),T(feedback_generated_nack),
           T(feedback_enqueue_failed),T(preflight_blocked[0]),T(preflight_blocked[1]),T(preflight_blocked[2]),T(preflight_control_blocked),
           T(feedback_ack_sent),T(feedback_ack_wait_ms_total),(unsigned)b->trace.feedback_ack_wait_ms_max,
           T(feedback_window_sent),T(feedback_window_wait_ms_total),(unsigned)b->trace.feedback_window_wait_ms_max);
    printf("will_wcp_v1,reliability_driver,role=%u,phase=%u,which=%s,"
           "window_busy_p0=%u,window_busy_p1=%u,window_busy_p2=%u,window_busy_feedback=%u,window_busy_business=%u,window_busy_maintenance=%u,"
           "window_blocked_us=%llu,cb_rate6=%u,cb_rate24=%u,cb_rate_other=%u,cb_rate_unknown=%u,"
           "cb_fail6=%u,cb_fail24=%u,cb_fail_other=%u,cb_fail_unknown=%u,"
           "window_preflight_p0=%u,window_preflight_p1=%u,window_preflight_p2=%u,"
           "window_preflight_feedback=%u,window_preflight_business=%u,window_preflight_maintenance=%u,"
           "callback_gap_samples=%u,callback_gap_us_total=%llu,callback_gap_us_max_lifetime=%u,"
           "rx_queue_samples=%u,rx_queue_us_total=%llu,rx_queue_us_max_lifetime=%u\n",
           id,phase,window,D(window_busy_lane[0]),D(window_busy_lane[1]),D(window_busy_lane[2]),
           D(window_busy_feedback),D(window_busy_business),D(window_busy_maintenance),
           (unsigned long long)(b->driver.window_blocked_us-a->driver.window_blocked_us),
           D(cb_rate6),D(cb_rate24),D(cb_rate_other),D(cb_rate_unknown),
           D(cb_fail6),D(cb_fail24),D(cb_fail_other),D(cb_fail_unknown),
           D(window_preflight_blocked[0]),D(window_preflight_blocked[1]),D(window_preflight_blocked[2]),
           D(window_preflight_feedback),D(window_preflight_business),D(window_preflight_maintenance),
           D(callback_gap_samples),(unsigned long long)(b->driver.callback_gap_us_total-a->driver.callback_gap_us_total),
           (unsigned)b->driver.callback_gap_us_max,D(rx_queue_samples),
           (unsigned long long)(b->driver.rx_queue_us_total-a->driver.rx_queue_us_total),(unsigned)b->driver.rx_queue_us_max);
#endif
#ifdef CONFIG_WILL_TEST_WCP_ADAPTIVE_FEEDBACK
    for(unsigned k=0;k<3;++k) {
        printf("will_wcp_v1,adaptive_rto,role=%u,phase=%u,which=%s,class_index=%u,rto_start_ms=%u,rto_end_ms=%u,"
               "rtt_samples=%u,rtt_ms_total=%u,rtt_ms_max_lifetime=%u,rto_ms_total=%u,rto_ms_max_lifetime=%u,"
               "karn_skips=%u,window_samples=%u,terminal_samples=%u,rto_backoffs=%u\n",
               id,phase,window,k,(unsigned)a->class_rto[k],(unsigned)b->class_rto[k],
               T(multi_rtt_samples[k]),T(multi_rtt_ms_total[k]),(unsigned)b->trace.multi_rtt_ms_max[k],
               T(multi_rto_ms_total[k]),(unsigned)b->trace.multi_rto_ms_max[k],
               T(multi_karn_skips[k]),T(multi_window_samples[k]),T(multi_terminal_samples[k]),T(multi_rto_backoffs[k]));
    }
    printf("will_wcp_v1,adaptive_feedback,role=%u,phase=%u,which=%s,"
           "multi_probe_sent=%u,multi_probe_deferred=%u,multi_probe_feedback=%u,"
           "feedback_priority_overtakes=%u,feedback_priority_fairness=%u,feedback_gap_reports=%u,feedback_quiet_reports=%u,feedback_progress_reports=%u,"
           "credit_wait_armed=%u,credit_wait_suppressed=%u,credit_wait_released=%u,credit_wake_markers_skipped=%u,"
           "feedback_observed=%u,feedback_retry_ordered=%u,feedback_retry_late_ack=%u,feedback_retry_late_window=%u,feedback_retry_ambiguous=%u,"
           "feedback_dispatch_us_total=%u,feedback_dispatch_us_max_lifetime=%u\n",
           id,phase,window,T(multi_probe_sent),T(multi_probe_deferred),T(multi_probe_feedback),
           T(feedback_priority_overtakes),T(feedback_priority_fairness),T(feedback_gap_reports),T(feedback_quiet_reports),T(feedback_progress_reports),
           T(credit_wait_armed),T(credit_wait_suppressed),T(credit_wait_released),D(credit_wake_markers_skipped),
           T(feedback_observed),T(feedback_retry_ordered),T(feedback_retry_late_ack),T(feedback_retry_late_window),T(feedback_retry_ambiguous),
           T(feedback_dispatch_us_total),(unsigned)b->trace.feedback_dispatch_us_max);
#endif
    for(unsigned t=1;t<WILL_WCP_TYPE_COUNT;++t) {
        unsigned tx=T(tx[t]),rx=T(rx[t]);
        if(tx||rx)printf("will_wcp_v1,type,role=%u,phase=%u,which=%s,type=%u,tx=%u,rx=%u\n",id,phase,window,t,tx,rx);
    }
#undef N
#undef T
#undef D
    export_pause(2);
}
static void dump(probe_t *p) {
    for(unsigned i=0;i<PHASES;++i) if(p->phase[i].valid) {
        phase_cfg_t c=config(i);phase_record_t *r=&p->phase[i];
        printf("will_wcp_v1,phase,role=%u,phase=%u,feature=%u,candidate=%u,mixed=%u,pair=%u,p0=%u,page=%u,code=%u,failures=%u,provider_requests=%u,provider_responses=%u,boundary_retries=%u"
#ifdef WILL_POLICY_STRICT_BARRIER
               ",selected_phy=%u,frame_limit=%u,stride=%u,single=%u,max_message=%u,compact=%u,secure=%u"
#endif
#ifdef WILL_POLICY_FIXED24
               ",feedback_grace_ms=%u,lane_preflight=%u,coalesced_wake=%u"
#endif
#ifdef CONFIG_WILL_TEST_WCP_ADAPTIVE_FEEDBACK
               ",multi_rto=%u,feedback_priority=%u,credit_wait=%u,warmup_ops=%u,warmup_rounds=%u,warmup_requests=%u,warmup_responses=%u"
#endif
               "\n",
               p->id,i,c.feature,c.candidate,c.mixed,c.pair,r->p0,r->page,r->code,r->failures,r->requests,r->responses,r->boundary_retries
#ifdef WILL_POLICY_STRICT_BARRIER
#ifdef WILL_POLICY_FIXED24
               ,(unsigned)WILL_ESPNOW_PHY_FIXED_DATA,
#else
               ,(unsigned)(!c.candidate?WILL_ESPNOW_PHY_PROFILE:c.feature==5?WILL_ESPNOW_PHY_FIXED_CONTROL:
                           c.feature==6?WILL_ESPNOW_PHY_FIXED_DATA:WILL_ESPNOW_PHY_BUSY_LEASE),
#endif
               (unsigned)r->start.limits.frame_limit,(unsigned)r->start.limits.payload_stride,
               (unsigned)r->start.limits.single_payload,(unsigned)r->start.limits.max_message,
               (unsigned)r->start.limits.compact,(unsigned)r->start.limits.secure
#endif
#ifdef WILL_POLICY_FIXED24
               ,c.candidate&&c.feature==8?20u:0u,(unsigned)(c.candidate&&c.feature==9),(unsigned)(c.candidate&&c.feature==10)
#endif
#ifdef CONFIG_WILL_TEST_WCP_ADAPTIVE_FEEDBACK
               ,(unsigned)(c.candidate&&(c.feature==11||c.feature==14)),
               (unsigned)(c.candidate&&(c.feature==12||c.feature==14)),
               (unsigned)(c.candidate&&(c.feature==13||c.feature==14)),
               r->warmup_ops,r->warmup_rounds,r->warmup_requests,r->warmup_responses
#endif
        );
        dump_window(p->id,i,"idle",&r->start,&r->idle);
        if(p->id==1) {
            dump_window(p->id,i,"complete",&r->idle,&r->complete);
            dump_window(p->id,i,"drained",&r->idle,&r->drained);
        } else dump_window(p->id,i,"provider",&r->start,&r->drained);
        /* Radio is already stopped: pace the USB export and let IDLE run. */
        export_pause(5);
    }
    for(unsigned i=0;i<p->count;++i) {
        const op_record_t *r=&p->records[i];
        printf("will_wcp_v1,op,role=%u,phase=%u,op=%u,seq=%u,status=%u,us=%u,bytes=%u,rounds=%u,code_frames=%u\n",
               p->id,(unsigned)r->phase,(unsigned)r->op,(unsigned)r->seq,(unsigned)r->status,
               (unsigned)r->us,(unsigned)r->bytes,(unsigned)r->rounds,(unsigned)r->data_frames);
        if((i&31u)==31u) export_pause(5);
    }
    export_pause(100);
    printf("will_wcp_v1,result,role=%u,pass=%u,reason=%d,phases=%u,failures=%u,overflow=%u,ops=%u\n",
           p->id,(unsigned)(p->state==FINISHED&&!p->failures&&!p->overflow),
           p->terminal_reason,p->id==1?p->phase_index:p->provider_next,p->failures,p->overflow,p->count);
    /* A single distinct export marker, not a second result; capture must wait
     * for both markers. No measured work remains by this point. */
    export_pause(150);
    printf("will_wcp_v1,export_done,role=%u,phases=%u,ops=%u,version=1\n",
           p->id,p->id==1?p->phase_index:p->provider_next,p->count);
    export_pause(250);
}
void bench_runtime(const bench_profile_t *profile) {
    probe_t *p=heap_caps_calloc(1,sizeof(*p),MALLOC_CAP_SPIRAM);
    if(!p){puts("will_wcp_v1,FAIL,allocate");return;}
    p->id=profile->wcp.local_id;p->peer=3-p->id;p->state=JOINING;
    if(p->id<1||p->id>2||!profile->wcp.secure) {puts("will_wcp_v1,FAIL,profile");return;}
    p->phase=heap_caps_calloc(PHASES,sizeof(*p->phase),MALLOC_CAP_SPIRAM);
    p->records=p->id==1?heap_caps_calloc(MAX_RECORDS,sizeof(*p->records),MALLOC_CAP_SPIRAM):NULL;
    p->image_bytes=p->id==2?heap_caps_malloc(WILL_CODE_SIZE,MALLOC_CAP_SPIRAM):NULL;
    p->received=p->id==1?heap_caps_malloc(WILL_CODE_SIZE,MALLOC_CAP_SPIRAM):NULL;
    if(!p->phase||(p->id==1&&(!p->records||!p->received))||(p->id==2&&!p->image_bytes)) {
        puts("will_wcp_v1,FAIL,buffers");return;
    }
    p->image.unit=(will_code_unit_t){.id=7,.version=1,.abi=1,.provider=2,
                                   .logical_address=WILL_CODE_BASE,.byte_size=WILL_CODE_SIZE};
    /* Digest bytes are the original proven 64KiB RV32 fixture, initialized below. */
    memcpy(p->image.unit.sha256,code_sha,32);
    p->manifest=(will_code_manifest_t){.pages=&p->image,.count=1};
    if(p->image_bytes) {
        uint32_t *words=(uint32_t *)p->image_bytes;
        for(unsigned i=0;i<WILL_CODE_SIZE/4;++i)words[i]=0x00000013;
        words[0]=0x00150513;words[1]=0x00008067;
        if(!will_wcode_page_matches_digest(&p->image,p->image_bytes,WILL_CODE_SIZE)) {
            puts("will_wcp_v1,FAIL,image_digest");return;
        }
        p->blob=(will_wcode_blob_t){.id=7,.bytes=p->image_bytes,.size=WILL_CODE_SIZE};
    }
    p->net=will_wcp_create(&profile->wcp);
    if(!p->net||!will_wcp_trace_attach(p->net,&p->trace)){puts("will_wcp_v1,FAIL,net");return;}
    will_wcp_providers_t providers={.page=page_provider,.code=code_provider,.ctx=p};
    p->rpc=will_wcp_rpc_create(p->net,&providers);
    will_wcode_wcp_config_t wc={.pages=&p->manifest,.images=p->id==2?&p->blob:NULL,
                               .image_count=p->id==2,.peer_ready=ready,.ctx=p};
    p->code_service=will_wcode_wcp_create(p->net,&wc);
    if(!p->rpc||!p->code_service||will_wcp_start(p->net)!=WILL_WCP_OK) {
        puts("will_wcp_v1,FAIL,start");return;
    }
    will_wcode_wcp_bind_rpc(p->code_service,p->rpc);
    printf("will_wcp_v1,start,role=%u,phases=%u,samples=%u,pairs=%u,features=%u\n",p->id,PHASES,SAMPLES,PAIRS,FEATURES);
    p->stage_since=now_us();
    uint64_t deadline=p->stage_since+UINT64_C(900000000);
    while(p->state!=FINISHED&&p->state!=FAILED&&now_us()<deadline&&
          will_wcp_espnow_step(p->net,owner_tick,p)) {}
    if(p->state!=FINISHED&&p->state!=FAILED)abort_probe(p,-9);
    /* All measurement phases complete before serial output; no data/Flash
     * logging in callback. Stop first to avoid accumulated console load. */
    will_wcp_stop(p->net);
    dump(p);
    will_wcode_wcp_destroy(p->code_service);
    will_wcp_rpc_destroy(p->rpc);
    will_wcp_destroy(p->net);
    free(p->phase);free(p->records);free(p->received);free(p->image_bytes);free(p);
}
