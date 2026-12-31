/* HOST MODEL ONLY: tests actual mode4 page_pool branch with mprotect-backed
 * mock guard ops. Not ESP32 PMA, WCP authentication, or interrupt proof. */
#define _GNU_SOURCE
#include "willos/mm/page_pool.h"
#include "willos/mm/pair_guard.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <signal.h>
#include <unistd.h>
enum{PAGE=4096,SIZE=16384};
typedef struct {will_page_pool_t *p;uint8_t *va;bool open;} guard_t;
static guard_t g[2];
static guard_t *get(const will_page_pool_t*p){
 if(!p)return NULL; for(unsigned i=0;i<2;i++)if(g[i].p==p)return &g[i];return NULL;
}
bool will_pair_guard_bind(will_page_pool_t*p){
 for(unsigned i=0;i<2;i++)if(!g[i].p){
  void*v=mmap(NULL,SIZE,PROT_NONE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);assert(v!=MAP_FAILED);
  g[i]=(guard_t){p,v,false};return true;
 }return false;
}
bool will_pair_guard_bound(const will_page_pool_t*p){return get(p)!=NULL;}
bool will_pair_guard_single(const will_page_pool_t*p){return get(p)!=NULL;}
void *will_pair_guard_addr(const will_page_pool_t*p,unsigned pg){guard_t*x=get(p);return x&&pg==0?x->va:NULL;}
bool will_pair_guard_copy(will_page_pool_t*p,unsigned pg,uint8_t*st,bool grant){
 guard_t*x=get(p);if(!x||pg||st!=x->va)return false;
 if(mprotect(x->va,PAGE,grant?PROT_READ|PROT_WRITE:PROT_NONE))abort();
 x->open=grant;return true;
}
bool will_pair_guard_single_bytes(will_page_pool_t*p,unsigned pg,void *private_buf,bool write){
 guard_t*x=get(p);if(!x||pg||x->open||(!private_buf&&!write))return false;
 uintptr_t a=(uintptr_t)x->va,b=(uintptr_t)private_buf;
 if(b&&(b>UINTPTR_MAX-PAGE||!(b+PAGE<=a||b>=a+SIZE)))return false;
 for(unsigned off=0;off<PAGE;off+=256){
   assert(!mprotect(x->va,PAGE,write?PROT_READ|PROT_WRITE:PROT_READ));
   if(write){if(private_buf)memcpy(x->va+off,(char*)private_buf+off,256);else memset(x->va+off,0,256);}
   else memcpy((char*)private_buf+off,x->va+off,256);
   assert(!mprotect(x->va,PAGE,PROT_NONE));
 }
 return true;
}
void will_pair_guard_close(will_page_pool_t*p){guard_t*x=get(p);if(x){assert(!munmap(x->va,SIZE));*x=(guard_t){0};}}
static void denied(volatile uint8_t*v,bool write){
 pid_t pid=fork();assert(pid>=0);
 if(pid==0){if(write)*v=19;else {volatile unsigned y=*v;(void)y;}_exit(0);}
 int st;assert(waitpid(pid,&st,0)==pid);assert(WIFSIGNALED(st)&&WTERMSIG(st)==SIGSEGV);
}
int main(void){
 will_page_pool_t a={0},b={0};assert(will_page_pool_open(&a)&&will_page_pool_open(&b));
 assert(will_page_pool_enable_guarded(&a)&&will_page_pool_enable_guarded(&b));
 uint8_t *av=will_page_pool_reserve(&a,0);assert(av&&av==will_page_pool_guard_address(&a,0));
 uint8_t *private_page=will_page_pool_reserve(&a,1);
 assert(private_page&&private_page!=av&&!will_page_pool_guard_address(&a,1));
 assert(will_page_pool_fixture_page(&a,0)&&!will_page_pool_fixture_page(&a,1));
 assert(will_page_pool_single_page(&a,0)&&!will_page_pool_single_page(&a,1));
 will_page_pool_publish(&a,1);assert(will_page_pool_access(&a,1,256)==private_page);
 memset(private_page,0x72,PAGE);assert(will_page_pool_grant(&a,1));will_page_pool_freeze(&a,1);
 assert(will_page_pool_frozen_data(&a,1)==private_page);for(unsigned i=0;i<PAGE;i++)assert(private_page[i]==0x72);
 will_page_pool_release(&a,1,private_page);denied(av,0);denied(av,1);
 assert(!will_page_pool_frozen_data(&a,0));
 uint8_t tx[PAGE],orig[PAGE];for(unsigned i=0;i<PAGE;i++)orig[i]=(uint8_t)(i*13+7);
 assert(will_page_pool_snapshot_into(&a,0,tx));for(unsigned i=0;i<PAGE;i++)assert(!tx[i]); /* reserve scrub */
 will_page_pool_publish(&a,0);assert(will_page_pool_grant(&a,0));memcpy(av,orig,PAGE);
 assert(!will_page_pool_snapshot_into(&a,0,tx));will_page_pool_freeze(&a,0);denied(av,0);denied(av,1);
 assert(will_page_pool_snapshot_into(&a,0,tx)&&!memcmp(tx,orig,PAGE)); /* first reserve/fill */
 memset(tx,0x55,PAGE);   /* synthetic failed submit discards private transfer buffer */
 assert(!will_page_pool_frozen_data(&a,0));denied(av,1);
 assert(will_page_pool_snapshot_into(&a,0,tx)&&!memcmp(tx,orig,PAGE)); /* retry immutable */
 uint8_t *bv=will_page_pool_reserve(&b,0);assert(bv&&bv==will_page_pool_guard_address(&b,0));
 assert(!will_page_pool_store_staged(&b,0,bv,tx,PAGE-1));
 assert(!will_page_pool_store_staged(&b,0,bv,bv,PAGE)); /* overlap refused */
 assert(will_page_pool_store_staged(&b,0,bv,tx,PAGE));denied(bv,1);denied(av,1);
 will_page_pool_publish(&b,0);assert(will_page_pool_grant(&b,0));assert(!memcmp(bv,orig,PAGE));
 for(unsigned i=0;i<PAGE;i++)bv[i]^=0xff;
 assert(!will_page_pool_store_staged(&b,0,bv,tx,PAGE));/* late duplicate when already VALID not accepted */
 for(unsigned i=0;i<PAGE;i++)assert(bv[i]==(uint8_t)(orig[i]^0xff));
 /* ACK arrives; old source scrub remains DENY. Target freezes for reverse. */
 will_page_pool_release(&a,0,av);denied(av,1);
 will_page_pool_freeze(&b,0);denied(bv,1);
 assert(will_page_pool_snapshot_into(&b,0,tx));for(unsigned i=0;i<PAGE;i++)assert(tx[i]==(uint8_t)(orig[i]^0xff));
 av=will_page_pool_reserve(&a,0);assert(av);
 assert(will_page_pool_store_staged(&a,0,av,tx,PAGE));denied(av,1);
 will_page_pool_publish(&a,0);assert(will_page_pool_grant(&a,0));
 assert(!memcmp(av,tx,PAGE));assert(!will_page_pool_store_staged(&a,0,av,orig,PAGE));
 will_page_pool_release(&b,0,bv);denied(bv,1);
 will_page_pool_release(&a,0,av);denied(av,1);
 av=will_page_pool_reserve(&a,0);assert(av);assert(will_page_pool_snapshot_into(&a,0,tx));
 for(unsigned i=0;i<PAGE;i++)assert(!tx[i]);will_page_pool_release(&a,0,av);
 will_page_pool_close(&a);will_page_pool_close(&b);
 puts("MODE4 page_pool host mock PASS: reserve/scrub/DENY, re-copy retry, stage overlap, valid duplicate refusal, reverse transfer");
}
