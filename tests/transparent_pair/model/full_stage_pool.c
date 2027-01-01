/* Host-only P0 full-overwrite pool test. mprotect models DENY; no ESP32
 * registers, RF, authentication, hardware timing or interrupt proof. Build:
 * cc -std=c11 -Wall -Wextra -Werror -DCONFIG_WILL_TEST_DUAL_GUARD=1 \
 *   -Ifirmware/components/will_mm/include tests/transparent_pair/model/full_stage_pool.c \
 *   firmware/components/will_mm/src/page_pool.c -o /tmp/full-stage-pool
 */
#define _GNU_SOURCE
#include "willos/mm/page_pool.h"
#include "willos/mm/pair_guard.h"
#include <assert.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
enum{PAGE=4096,PAGES=256,SIZE=PAGE*PAGES};
static will_page_pool_t *bound;
static uint8_t *base;
static bool prepare_range=true,opened[PAGES],fail_partial;
static unsigned scrubs,full_writes;
bool will_pair_guard_range_prepared(void){return prepare_range;}
bool will_pair_guard_bind(will_page_pool_t*p){
    if(bound)return bound==p;
    if(!prepare_range)return false;
    base=mmap(NULL,SIZE,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    assert(base!=MAP_FAILED);
    memset(base,0xa5,SIZE); /* prove a new reservation need not start zero */
    assert(!mprotect(base,SIZE,PROT_NONE));
    bound=p;return true;
}
bool will_pair_guard_bound(const will_page_pool_t*p){return p&&p==bound;}
bool will_pair_guard_range(const will_page_pool_t*p){return prepare_range&&will_pair_guard_bound(p);}
bool will_pair_guard_single(const will_page_pool_t*p){return will_pair_guard_bound(p);}
void *will_pair_guard_addr(const will_page_pool_t*p,unsigned pg){
    return will_pair_guard_bound(p)&&pg<PAGES?base+pg*PAGE:NULL;
}
bool will_pair_guard_copy(will_page_pool_t*p,unsigned pg,uint8_t*st,bool grant){
    if(!will_pair_guard_bound(p)||pg>=PAGES||st!=base+pg*PAGE)return false;
    assert(!mprotect(st,PAGE,grant?PROT_READ|PROT_WRITE:PROT_NONE));
    opened[pg]=grant;return true;
}
static bool private_buffer(const void*buf,size_t n){
    uintptr_t a=(uintptr_t)base,b=(uintptr_t)buf;
    return buf&&n&&b<=UINTPTR_MAX-n&&(b+n<=a||b>=a+SIZE);
}
bool will_pair_guard_private_buffer(const will_page_pool_t*p,const void*buf,size_t n){
    return will_pair_guard_range(p)&&private_buffer(buf,n);
}
bool will_pair_guard_single_bytes(will_page_pool_t*p,unsigned pg,void*buf,bool write){
    if(!will_pair_guard_bound(p)||pg>=PAGES||opened[pg]||
       (!buf&&!write)||(buf&&!private_buffer(buf,PAGE)))return false;
    uint8_t *va=base+pg*PAGE;
    if(write&&!buf)++scrubs;
    if(write&&buf)++full_writes;
    for(unsigned off=0;off<PAGE;off+=256){
        assert(!mprotect(va,PAGE,write?PROT_READ|PROT_WRITE:PROT_READ));
        if(write){
            if(buf)memcpy(va+off,(uint8_t *)buf+off,256);
            else memset(va+off,0,256);
        }else memcpy((uint8_t *)buf+off,va+off,256);
        assert(!mprotect(va,PAGE,PROT_NONE));
        if(fail_partial&&write&&buf)return false;
    }
    return true;
}
bool will_pair_guard_copy_live(will_page_pool_t*p,unsigned pg,uint32_t off,void*buf,size_t n,bool write){
    (void)p;(void)pg;(void)off;(void)buf;(void)n;(void)write;return false;
}
bool will_pair_guard_end_scope(will_page_pool_t*p){
    if(!will_pair_guard_range(p))return false;
    assert(!mprotect(base,SIZE,PROT_NONE));memset(opened,0,sizeof opened);return true;
}
void will_pair_guard_close(will_page_pool_t*p){
    if(will_pair_guard_bound(p)){assert(!munmap(base,SIZE));base=NULL;bound=NULL;}
}
static void denied(volatile uint8_t *va,bool write){
    pid_t pid=fork();assert(pid>=0);
    if(!pid){if(write)*va=0x35;else {volatile uint8_t x=*va;(void)x;}_exit(0);}
    int st;assert(waitpid(pid,&st,0)==pid);
    assert(WIFSIGNALED(st)&&WTERMSIG(st)==SIGSEGV);
}
static void refuse_publish(will_page_pool_t*p,unsigned page){
    pid_t pid=fork();assert(pid>=0);
    if(!pid){will_page_pool_publish(p,page);_exit(0);}
    int st;assert(waitpid(pid,&st,0)==pid);
    assert(WIFSIGNALED(st)&&WTERMSIG(st)==SIGABRT);
}
int main(void){
    will_page_pool_t p={0};
    assert(will_page_pool_open(&p)&&will_page_pool_guarded_range(&p));
    uint8_t src[PAGE],scratch[PAGE];for(unsigned i=0;i<PAGE;i++)src[i]=(uint8_t)(i*13+7);
    unsigned pg=PAGES-1;uint8_t *stage=will_page_pool_reserve_full(&p,pg);
    assert(stage==base+pg*PAGE&&scrubs==0&&will_page_pool_test(&p.needs_full,pg));
    assert(!will_page_pool_test(&p.valid,pg)&&!will_page_pool_grant(&p,pg));
    assert(!will_page_pool_snapshot_into(&p,pg,scratch)&&!will_page_pool_frozen_data(&p,pg));
    denied(stage,false);denied(stage,true);refuse_publish(&p,pg);
    assert(!will_page_pool_store_staged(&p,pg,stage,src,PAGE-1)&&full_writes==0);
    fail_partial=true;
    assert(!will_page_pool_store_staged(&p,pg,stage,src,PAGE)&&full_writes==1);
    assert(will_page_pool_test(&p.needs_full,pg));
    denied(stage,false);refuse_publish(&p,pg);
    fail_partial=false;will_page_pool_release(&p,pg,stage);
    assert(scrubs==1&&!will_page_pool_test(&p.needs_full,pg));
    stage=will_page_pool_reserve(&p,pg);
    assert(scrubs==2&&will_page_pool_snapshot_into(&p,pg,scratch));
    for(unsigned i=0;i<PAGE;i++)assert(!scratch[i]);
    will_page_pool_release(&p,pg,stage);assert(scrubs==3);
    stage=will_page_pool_reserve_full(&p,pg);
    assert(scrubs==3&&will_page_pool_test(&p.needs_full,pg));
    assert(will_page_pool_store_staged(&p,pg,stage,src,PAGE)&&full_writes==2);
    assert(!will_page_pool_test(&p.needs_full,pg));
    denied(stage,false);
    will_page_pool_publish(&p,pg);denied(stage,true);
    assert(will_page_pool_grant(&p,pg)&&!memcmp(stage,src,PAGE));
    assert(!will_page_pool_store_staged(&p,pg,stage,src,PAGE));
    will_page_pool_release(&p,pg,stage);assert(scrubs==4);
    will_page_pool_close(&p);
    /* Old service-private pool must keep its normal zeroing reserve API. */
    prepare_range=false;
    assert(will_page_pool_open(&p));
    stage=will_page_pool_reserve_full(&p,pg);
    assert(stage&&!will_page_pool_test(&p.needs_full,pg));
    for(unsigned i=0;i<PAGE;i++)assert(!stage[i]);
    will_page_pool_release(&p,pg,stage);will_page_pool_close(&p);
    puts("P0 full-stage host model PASS: page255 DENY, no preclear, incomplete/short write blocks publish, cancel scrubs, normal alloc zero, full overwrite publish, legacy zero");
}
