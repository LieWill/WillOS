#pragma once
#include <stdbool.h>
#include <stdint.h>
/* A model of 3 application grants. Each entry denotes a power-of-two,
 * naturally aligned span of pages that have actually been authorized. */
typedef struct { uint16_t first,count; uint32_t stamp; } will_pma_span_t;
typedef struct { will_pma_span_t slots[3]; uint32_t tick; } will_pma_range_model_t;
/* LRU stamps affect replacement only, not hardware permissions. Empty slots
 * have no geometry; a changed nonempty old slot must be cleared before any set. */
static inline __attribute__((always_inline)) unsigned will_pma_span_changed(const will_pma_range_model_t *old,const will_pma_range_model_t *next){
 unsigned mask=0;for(unsigned i=0;i<3;i++){
  will_pma_span_t a=old->slots[i],b=next->slots[i];
  if(a.count!=b.count||(a.count&&a.first!=b.first))mask|=1u<<i;
 }
 return mask;
}
static inline int will_pma_span_find(const will_pma_range_model_t *m,unsigned page){
 for(int i=0;i<3;i++)if(m->slots[i].count && page>=m->slots[i].first && page-m->slots[i].first<m->slots[i].count)return i;
 return -1;
}
static inline uint32_t will_pma_tick(will_pma_range_model_t *m){
 if(m->tick==UINT32_MAX){ /* preserve recency ordering across wrap */
   uint32_t old[3];for(int i=0;i<3;i++)old[i]=m->slots[i].stamp;
   for(int i=0;i<3;i++)if(m->slots[i].count){uint32_t r=1;for(int j=0;j<3;j++)if(m->slots[j].count && old[j]<old[i])r++;m->slots[i].stamp=r;}
   m->tick=3;
 }
 return ++m->tick;
}
static inline bool will_pma_span_grant(will_pma_range_model_t *m,unsigned page){
 if(page>=256)return false;
 int s=will_pma_span_find(m,page);uint32_t t=will_pma_tick(m);
 if(s>=0){m->slots[s].stamp=t;return true;}
 unsigned f=page,n=1;int dst=-1;
 for(;;){int buddy=-1;unsigned other=f^n;
  for(int i=0;i<3;i++)if(m->slots[i].count==n && m->slots[i].first==other){buddy=i;break;}
  if(buddy<0)break;
  m->slots[buddy]=(will_pma_span_t){0};dst=buddy;if(other<f)f=other;n*=2;
 }
 if(dst<0)for(int i=0;i<3;i++)if(!m->slots[i].count){dst=i;break;}
 if(dst<0){dst=0;for(int i=1;i<3;i++)if(m->slots[i].stamp<m->slots[dst].stamp)dst=i;}
 m->slots[dst]=(will_pma_span_t){f,n,t};return true;
}
static inline void will_pma_span_revoke(will_pma_range_model_t *m,unsigned page){int s=will_pma_span_find(m,page);if(s>=0)m->slots[s]=(will_pma_span_t){0};}

/* Clip shadow grants against authoritative local validity. Invalid geometry
 * fails closed. Span validity checks use bitmap words, not a page scan,
 * including the 256-page case. Used in the cache-off-safe switch hook. */
static inline __attribute__((always_inline)) bool will_pma_span_filter_valid(
    will_pma_range_model_t *m,const uint32_t valid[8]){
 for(unsigned i=0;i<3;++i){
  will_pma_span_t s=m->slots[i];
  if(!s.count)continue;
  unsigned n=s.count,end=s.first+n;
  if(n>256u||end>256u||(n&(n-1u))||(s.first&(n-1u)))return false;
  for(unsigned p=s.first;p<end;){
   unsigned lo=p%32u,step=end-p;
   if(step>32u-lo)step=32u-lo;
   uint32_t mask=step==32u?UINT32_MAX:((UINT32_C(1)<<step)-1u)<<lo;
   if((valid[p/32u]&mask)!=mask){m->slots[i]=(will_pma_span_t){0};break;}
   p+=step;
  }
 }
 return true;
}
