#include "willos/mm/pma_range_model.h"
#include <assert.h>
#include <stdio.h>
static void verify(will_pma_range_model_t *m){bool seen[256]={0};for(int i=0;i<3;i++){will_pma_span_t s=m->slots[i];if(!s.count)continue;assert((s.count&(s.count-1))==0&&s.first%s.count==0&&s.first+s.count<=256);for(unsigned j=0;j<s.count;j++){assert(!seen[s.first+j]);seen[s.first+j]=true;}}}
/* Model CSR transition scheduling, with actual shared change-mask helper.
 * A set() is three CSR writes (cfg=OFF, addr, cfg), with independent hardware
 * readback. A simulated failure must expose no grant after fail-closed. */
static unsigned old_calls,new_calls;
static bool geom_eq(const will_pma_range_model_t *a,const will_pma_range_model_t *b){return !will_pma_span_changed(a,b);}
static void no_extra(const will_pma_range_model_t *hw,const will_pma_range_model_t *old,const will_pma_range_model_t *next){
 verify((will_pma_range_model_t*)hw);
 for(unsigned p=0;p<256;p++)if(will_pma_span_find(hw,p)>=0)
  assert(will_pma_span_find(old,p)>=0||will_pma_span_find(next,p)>=0);
}
static unsigned transition(const will_pma_range_model_t *old,const will_pma_range_model_t *next,int fail,bool mismatch){
 will_pma_range_model_t hw=*old;
 unsigned mask=will_pma_span_changed(old,next),calls=0;
 if(mismatch){
  hw.slots[0]=(will_pma_span_t){255,1,0};
  assert(!geom_eq(&hw,old));
  goto closed;
 }
 for(unsigned i=0;i<3;i++)if((mask&(1u<<i))&&old->slots[i].count){
  hw.slots[i]=(will_pma_span_t){0};
  calls++;no_extra(&hw,old,next);
 }
 for(unsigned i=0;i<3;i++)if((mask&(1u<<i))&&next->slots[i].count){
  calls++;
  if((int)calls==fail)goto closed;
  hw.slots[i]=next->slots[i];no_extra(&hw,old,next);
 }
 assert(geom_eq(&hw,next));
 return calls;
closed:
 for(unsigned i=0;i<3;i++)hw.slots[i]=(will_pma_span_t){0};
 assert(geom_eq(&hw,&(will_pma_range_model_t){0}));
 return calls+3;
}
static unsigned delta_check(const will_pma_range_model_t *old,const will_pma_range_model_t *next){
 unsigned calls=transition(old,next,0,false),prior=3;
 for(unsigned i=0;i<3;i++)if(next->slots[i].count)prior++;
 assert(calls<=prior);
 old_calls+=prior;new_calls+=calls;
 return calls;
}
static void delta_cases(void){
 will_pma_range_model_t m={0},old=m;
 assert(delta_check(&old,&m)==0); /* no-op */
 will_pma_span_grant(&m,0);assert(delta_check(&old,&m)==1);old=m;
 will_pma_span_grant(&m,0);assert(delta_check(&old,&m)==0);old=m; /* stamp only */
 will_pma_span_grant(&m,1);assert(delta_check(&old,&m)==2);old=m; /* merge */
 will_pma_span_grant(&m,4);assert(delta_check(&old,&m)==1);old=m;
 will_pma_span_grant(&m,8);assert(delta_check(&old,&m)==1);old=m;
 will_pma_span_grant(&m,12);assert(delta_check(&old,&m)==2); /* fourth scatter replaces one */
 assert(transition(&old,&m,2,false)==5); /* failed install, then clear all */
 assert(transition(&old,&m,0,true)==3); /* bad CSR readback, clear all before set */
 old=m;will_pma_span_revoke(&m,4);assert(delta_check(&old,&m)==1);old=m;
 will_pma_span_revoke(&m,255);assert(delta_check(&old,&m)==0);old=m;
 m=(will_pma_range_model_t){0};assert(delta_check(&old,&m)==2);
 old=m;will_pma_span_grant(&m,0);will_pma_span_grant(&m,2);will_pma_span_grant(&m,3);
 delta_check(&old,&m);old=m;will_pma_span_grant(&m,1);
 assert(delta_check(&old,&m)==3); /* two old slots withdrawn, one 4-page grant */
 old=m;will_pma_span_revoke(&m,3);assert(delta_check(&old,&m)==1); /* conservative split */
}
int main(void){delta_cases();will_pma_range_model_t m={0};for(unsigned n=0;n<8;n++){assert(will_pma_span_grant(&m,n));verify(&m);}int j=will_pma_span_find(&m,7);assert(j>=0&&m.slots[j].count==8&&m.slots[j].first==0);will_pma_span_revoke(&m,3);for(int i=0;i<256;i++)assert(will_pma_span_find(&m,i)<0);for(unsigned n=0;n<256;n++){assert(will_pma_span_grant(&m,n));assert(will_pma_span_find(&m,n)>=0);verify(&m);}
 unsigned rnd=0x4aaa5b79;for(unsigned n=0;n<100000;n++){will_pma_range_model_t before=m;bool prev[256];for(int i=0;i<256;i++)prev[i]=will_pma_span_find(&m,i)>=0;rnd=rnd*1664525u+1013904223u;unsigned page=(rnd>>12)%256;if(rnd&1){assert(will_pma_span_grant(&m,page));assert(will_pma_span_find(&m,page)>=0);}else{will_pma_span_revoke(&m,page);assert(will_pma_span_find(&m,page)<0);}for(unsigned i=0;i<256;i++)if(will_pma_span_find(&m,i)>=0)assert(prev[i]||((rnd&1)&&i==page));verify(&m);delta_check(&before,&m);}m.tick=UINT32_MAX;assert(will_pma_span_grant(&m,255));verify(&m);printf("PMA delta modeled set calls %u -> %u; CSR writes %u -> %u\n",old_calls,new_calls,3*old_calls,3*new_calls);puts("PMA model PASS 256 aligned pages, conservative revoke and 100000 bounded randomized transitions");}
