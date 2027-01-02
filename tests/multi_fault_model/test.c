#include "willos/mm/pma_range_model.h"
#include "willos/wdsm/fault_join.h"
#include <assert.h>
#include <stdio.h>
static void no_other(const will_pma_range_model_t *a,const will_pma_range_model_t *b){
 for(unsigned pg=0;pg<256;++pg)
   if(will_pma_span_find(a,pg)>=0)assert(will_pma_span_find(b,pg)>=0);
}
int main(void){
 will_pma_range_model_t grants[2]={0},hw={0};
 uint32_t valid[8]={0};
 for(unsigned i=0;i<8;++i)valid[i]=UINT32_MAX;
 assert(will_pma_span_grant(&grants[0],0));
 assert(will_pma_span_grant(&grants[0],1));
 assert(will_pma_span_grant(&grants[1],32));
 assert(will_pma_span_grant(&grants[1],33));
 for(unsigned k=0;k<10000;++k){
  unsigned worker=k%2;hw=grants[worker];
  assert(will_pma_span_filter_valid(&hw,valid));
  no_other(&hw,&grants[worker]);
  assert(will_pma_span_find(&hw,(1u-worker)*32u)<0);
  hw=(will_pma_range_model_t){0}; /* owner */
  for(unsigned i=0;i<256;++i)assert(will_pma_span_find(&hw,i)<0);
 }
 /* Quarantine/freeze revokes BOTH parked grants before invalidating or
  * reusing a page. A stale shadow is conservatively filtered as well. */
 for(unsigned w=0;w<2;++w)assert(will_pma_span_grant(&grants[w],65));
 valid[2]&=~UINT32_C(2);
 for(unsigned w=0;w<2;++w){
  hw=grants[w];assert(will_pma_span_filter_valid(&hw,valid));
  assert(will_pma_span_find(&hw,65)<0);
  will_pma_span_revoke(&grants[w],65);
 }
 valid[2]|=UINT32_C(2);
 for(unsigned w=0;w<2;++w)assert(will_pma_span_find(&grants[w],65)<0);
 hw=(will_pma_range_model_t){.slots={{0,256,1}}};
 assert(will_pma_span_filter_valid(&hw,valid)&&will_pma_span_find(&hw,255)>=0);
 valid[7]&=~(UINT32_C(1)<<31);
 assert(will_pma_span_filter_valid(&hw,valid)&&will_pma_span_find(&hw,0)<0);
 hw=(will_pma_range_model_t){.slots={{2,4,1}}};
 assert(!will_pma_span_filter_valid(&hw,valid));
 assert(will_fault_joinable(1200,1200));
 assert(will_fault_joinable(50,1200));
 assert(!will_fault_joinable(1200,50));
 assert(!will_fault_joinable(0,1200));
 puts("multi-fault PMA shadow model PASS: 10000 switches, revoke, invalid spans and timeout coalescing");
}
