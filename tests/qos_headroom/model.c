/* Deterministic bounded local SDK-credit model. Uses actual WCP gate and
 * toggle functions plus common window function, not a physical RF timing test. */
#include "net_internal.h"
#include "willos/net/profile.h"
#include <assert.h>
#include <stdio.h>
typedef struct {
 will_net_profile_t profile;
 unsigned pending, transitions;
 bool ready, compatible, active, fault;
} driver_t;
static bool cap(void *ctx,bool ready){
 driver_t*d=ctx;
 if(!d->compatible||!d->active||d->fault){d->ready=false;return false;}
 if(d->ready!=ready){d->ready=ready;++d->transitions;}return true;
}
static bool waiting(void *ctx,uint8_t lane,uint8_t type){
 (void)type;driver_t*d=ctx;
 unsigned limit=will_net_credit_limit(&d->profile,lane,d->ready);
 return d->active&&!d->fault&&d->compatible&&d->pending&&d->pending>=limit;
}
static bool control_ready(void*ctx){
 driver_t*d=ctx;
 return d->active&&!d->fault&&d->compatible&&d->pending<d->profile.control.window;
}
static bool send_lane(void*ctx,uint8_t lane,uint8_t type){
 return !waiting(ctx,lane,type);
}
static void drain(driver_t*d){assert(d->pending);--d->pending;}
int main(void){
 driver_t d={.profile={{WILL_NET_HT20_72M2,2},{WILL_NET_HT20_72M2,4},16,1000},.compatible=true,.active=true};
 will_wcp_t*w=calloc(1,sizeof *w);assert(w);
 w->running=true;w->config.transport=(will_wcp_transport_t){.ctx=&d,
  .set_data_headroom=cap,.control_credit_ready=control_ready,
  .can_send_lane=send_lane,.credit_waiting=waiting};
 assert(!will_wcp_set_data_headroom(w,true)); /* wait callback mandatory */
 assert(will_wcp_set_credit_wait(w,true));assert(will_wcp_set_data_headroom(w,true));
 assert(!d.ready&&!d.transitions&&!w->headroom_business_only);
 assert(!will_wcp_set_headroom_business_only(NULL,true));
 assert(will_wcp_set_headroom_business_only(w,true));
 assert(w->headroom_business_only&&!d.ready&&!d.transitions);
 assert(will_wcp_set_headroom_business_only(w,false));
 for(unsigned i=0;i<4;i++){assert(!waiting(&d,WILL_WCP_P1,0));++d.pending;}
 assert(waiting(&d,WILL_WCP_P1,0));assert(!will_wcp_control_credit_ready(w));
 net_data_headroom(w,true);assert(d.ready&&d.pending==4);
 net_data_headroom(w,true);assert(d.transitions==1);
 /* Existing pending frames cannot be cancelled. Control needs three real
  * callbacks to regain the original P0 window; gate remains waitable. */
 net_credit_arm(w,UINT8_MAX,0);
 assert(net_credit_gate(w,0));assert(net_credit_gate(w,1));
 for(unsigned i=0;i<2;++i){drain(&d);assert(net_credit_gate(w,0));}
 drain(&d);assert(!net_credit_defer(w,0));assert(will_wcp_control_credit_ready(w));
 /* Data gate must be lane-specific after generic credit reopens. */
 assert(!net_credit_defer(w,1));
 net_credit_arm(w,WILL_WCP_P1,0);assert(net_credit_defer(w,1));
 assert(!net_credit_gate(w,0));
 /* P0 uses the second original slot even while data is capped at one. */
 assert(!waiting(&d,WILL_WCP_P0,0));++d.pending;
 assert(waiting(&d,WILL_WCP_P0,0));assert(net_credit_gate(w,1));
 drain(&d);assert(net_credit_gate(w,1));
 drain(&d);assert(!net_credit_defer(w,1));
 /* While no foreground ready restore original data window synchronously;
  * no pending completion needed to release a previously armed gate. */
 ++d.pending;net_credit_arm(w,WILL_WCP_P1,0);assert(net_credit_gate(w,1));
 net_data_headroom(w,false);assert(!d.ready&&!net_credit_defer(w,1));
 assert(!waiting(&d,WILL_WCP_P1,0));
 net_data_headroom(w,true);assert(d.ready);
 assert(will_wcp_set_headroom_business_only(w,true));assert(!d.ready&&!w->headroom_ready);
 net_data_headroom(w,true);assert(d.ready);
 assert(will_wcp_set_headroom_business_only(w,true));assert(d.ready); /* idempotent */
 assert(will_wcp_set_headroom_business_only(w,false));assert(!d.ready);
 net_data_headroom(w,true);assert(d.ready);
 assert(will_wcp_set_credit_wait(w,false));assert(!w->data_headroom&&!d.ready);
 /* Unknown backend mode / inactive / fault never promises a wake. */
 assert(will_wcp_set_credit_wait(w,true));d.compatible=false;
 assert(!will_wcp_set_data_headroom(w,true));assert(!will_wcp_control_credit_ready(w));
 d.compatible=true;assert(will_wcp_set_data_headroom(w,true));
 net_data_headroom(w,true);d.fault=true;
 assert(!will_wcp_control_credit_ready(w));assert(!net_credit_gate(w,0));
 assert(will_wcp_set_data_headroom(w,false));
 assert(!w->headroom_ready&&!w->data_headroom&&!d.ready);
 free(w);puts("headroom bounded credit model PASS");
}
