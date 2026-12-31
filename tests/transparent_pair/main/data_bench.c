/* Integration fixture: ordinary service-private WDSM page, not the
 * hardware-transparent page0. No application alias, no synchronous network
 * waits, no new protocol. All operations run on the runtime owner. */
#include "data_bench.h"
#include "willos/common/endian.h"
#include "willos/runtime/transport.h"
#include "esp_timer.h"
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
enum { BYTES=4096, FETCH_TIMEOUT=1500, APPLY_TIMEOUT=1500 };
typedef enum { OP_ALLOC,OP_INIT,OP_FETCH,OP_APPLY,OP_VERIFY,OP_LOCK } op_t;
typedef struct {
    atomic_bool busy;
    unsigned node;
    op_t op;
    will_mem_ref_t ref;
    unsigned length,request,arg,query;
    int64_t start;
    uint8_t buf[BYTES];
} command_t;
static command_t q;
static uint32_t base_word(unsigned i){return UINT32_C(0x12345678)+i*UINT32_C(0x9e3779b9);}
static uint32_t hash(const uint8_t *b,unsigned n){
    uint32_t h=UINT32_C(2166136261);
    for(unsigned i=0;i<n;i++) h=(h^b[i])*UINT32_C(16777619);
    return h;
}
static bool add_word(uint8_t *scratch,uint32_t n,uint32_t arg,uint32_t *out){
    if(!scratch||!out||n!=4)return false;
    *out=will_read_le(scratch,4)+arg;
    will_write_le(scratch,*out,4);
    return true;
}
const will_apply_entry_t kernel_data_methods[1]={{1,1,add_word}};
static long long elapsed(void){return (long long)(esp_timer_get_time()-q.start);}
static void end(void){fflush(stdout);atomic_store_explicit(&q.busy,false,memory_order_release);}
static void allocation_done(will_status_t status,will_page_id_t page,void *ctx){
    will_runtime_t *r=ctx;will_page_entry_t e={0};
    if(status==WILL_OK){
       if(page==0)status=WILL_ERR_REJECTED;
       else status=will_gaddr_query(will_runtime_addresses(r),page,&e);
    }
    printf("KDATA ALLOC node=%u status=%d page=%u va=%08llx gen=%lu ownership=%lu us=%lld\n",
      q.node,(int)status,(unsigned)page,(unsigned long long)q.ref.address,
      (unsigned long)q.ref.generation,(unsigned long)e.ownership,elapsed());end();
}
static void fetch_done(will_status_t status,void *ctx){
    (void)ctx;
    uint32_t v=0,h=0;
    if(status==WILL_OK){v=will_read_le(q.buf,4);h=hash(q.buf,q.length);}
    printf("KDATA FETCH node=%u status=%d bytes=%u value=%lu hash=%08lx us=%lld\n",
          q.node,(int)status,q.length,(unsigned long)v,(unsigned long)h,elapsed());end();
}
static void apply_done(will_wcp_rpc_result_t status,const uint8_t *result,size_t n,void *ctx){
    (void)ctx;unsigned code=255;uint32_t value=0;
    if(status==WILL_WCP_RPC_OK&&n==WILL_RPC_APPLY_REPLY_SIZE&&result){code=result[0];value=will_read_le(result+1,4);}
    printf("KDATA APPLY node=%u status=%d code=%u value=%lu request=%u us=%lld\n",
          q.node,(int)status,code,(unsigned long)value,q.request,elapsed());end();
}
static void apply_submit_failed(int status){
    printf("KDATA APPLY node=%u status=%d code=255 value=0 request=%u us=%lld\n",
          q.node,status,q.request,elapsed());end();
}
static void action(will_runtime_t *r,void *ctx){
    (void)ctx;
    if(!r){
       puts("KDATA CANCELLED");end();return;
    }
    will_wdsm_memory_t *m=will_runtime_memory(r);
    if(q.op==OP_ALLOC){
       will_status_t s=will_mem_alloc(m,BYTES,&q.ref,5000,allocation_done,r);
       if(s!=WILL_OK)allocation_done(s,UINT8_MAX,r);
       return;
    }
    if(q.op==OP_INIT){
       for(unsigned i=0;i<BYTES/4;i++)will_write_le(q.buf+i*4,base_word(i),4);
       will_status_t s=will_mem_write(m,q.ref,0,q.buf,BYTES);
       printf("KDATA INIT node=%u status=%d bytes=%u value=%lu hash=%08lx us=%lld\n",
         q.node,(int)s,BYTES,(unsigned long)(s==WILL_OK?base_word(0):0),
         (unsigned long)(s==WILL_OK?hash(q.buf,BYTES):0),elapsed());end();return;
    }
    if(q.op==OP_FETCH){
       memset(q.buf,0,sizeof q.buf);
       will_status_t s=will_mem_fetch(m,q.ref,0,q.buf,q.length,FETCH_TIMEOUT,fetch_done,NULL);
       if(s!=WILL_OK)fetch_done(s,NULL);
       return;
    }
    if(q.op==OP_APPLY){
       will_gaddr_space_t *dir=will_runtime_addresses(r);
       const will_member_view_t *v=will_runtime_members(r);
       will_page_id_t page;uint32_t off;will_page_entry_t e={0};
       if(!dir||!v||!will_gaddr_locate(dir,q.ref.address,&page,&off)||off){
           apply_submit_failed(WILL_ERR_INVALID);return;
       }
       will_status_t s=will_gaddr_query(dir,page,&e);
       if(s!=WILL_OK||!e.owner||e.owner>WILL_WCP_MAX_NODES||e.owner==q.node||!v->epoch[e.owner]){
           apply_submit_failed(s!=WILL_OK?s:WILL_ERR_REJECTED);return;
       }
       /* Deliberately keep caller supplied generation. The remote provider,
        * not host command parsing, must reject a stale generation. */
       will_apply_request_t a={.ref=q.ref,.owner=e.owner,.owner_epoch=v->epoch[e.owner],
           .request=q.request,.ownership=e.ownership,.offset=0,.length=4,
           .function=1,.version=1,.argument=q.arg};
       will_wcp_status_t result=will_runtime_apply(r,&a,q.query!=0,APPLY_TIMEOUT,apply_done,NULL);
       if(result!=WILL_WCP_OK)apply_submit_failed(result);
       return;
    }
    if(q.op==OP_VERIFY){
       unsigned errors=0;
       memset(q.buf,0,sizeof q.buf);
       will_status_t s=will_mem_read(m,q.ref,0,q.buf,BYTES);
       if(s==WILL_OK)for(unsigned i=0;i<BYTES/4;i++){
           uint32_t want=base_word(i)+(i?0:q.arg);
           errors+=(will_read_le(q.buf+i*4,4)!=want);
       }
       printf("KDATA VERIFY node=%u status=%d errors=%u bytes=%u value=%lu hash=%08lx us=%lld\n",
         q.node,(int)s,errors,BYTES,(unsigned long)(s==WILL_OK?will_read_le(q.buf,4):0),
         (unsigned long)(s==WILL_OK?hash(q.buf,BYTES):0),elapsed());end();return;
    }
    if(q.op==OP_LOCK){
       will_status_t s=will_mem_peer_lock(m,q.ref,q.arg!=0);
       printf("KDATA LOCK node=%u status=%d locked=%u us=%lld\n",
          q.node,(int)s,q.arg,elapsed());end();return;
    }
}
bool kernel_data_command(will_runtime_t *rt,unsigned id,const char *cmd){
    if(!rt||!cmd||strncmp(cmd,"ORD",3))return false;
    op_t op=OP_ALLOC;unsigned long long va=0;
    unsigned gen=0,n=0,request=0,arg=0,query=0;char tail;
    bool ok=false;
    if(!strcmp(cmd,"ORDALLOC")){op=OP_ALLOC;ok=id==2;}
    else if(!strncmp(cmd,"ORDINIT ",8)){
        op=OP_INIT;ok=id==2&&sscanf(cmd,"ORDINIT %llx %u %c",&va,&gen,&tail)==2;
    }else if(!strncmp(cmd,"ORDFETCH ",9)){
        op=OP_FETCH;ok=id==1&&sscanf(cmd,"ORDFETCH %llx %u %u %c",&va,&gen,&n,&tail)==3&&(n==4||n==BYTES);
    }else if(!strncmp(cmd,"ORDAPPLY ",9)){
        op=OP_APPLY;ok=id==1&&sscanf(cmd,"ORDAPPLY %llx %u %u %u %u %c",&va,&gen,&request,&arg,&query,&tail)==5&&request&&query<=1;
    }else if(!strncmp(cmd,"ORDVERIFY ",10)){
        op=OP_VERIFY;ok=id==2&&sscanf(cmd,"ORDVERIFY %llx %u %u %c",&va,&gen,&arg,&tail)==3;
    }else if(!strncmp(cmd,"ORDLOCK ",8)){
        op=OP_LOCK;ok=id==2&&sscanf(cmd,"ORDLOCK %llx %u %u %c",&va,&gen,&arg,&tail)==3&&arg<=1;
    }
    if(op!=OP_ALLOC&&(!va||va>UINT32_MAX||!gen))ok=false;
    if(!ok){printf("KDATA INVALID node=%u status=%d us=0\n",id,WILL_ERR_INVALID);fflush(stdout);return true;}
    bool idle=false;
    if(!atomic_compare_exchange_strong(&q.busy,&idle,true)){
        printf("KDATA BUSY node=%u status=%d us=0\n",id,WILL_ERR_BUSY);fflush(stdout);return true;
    }
    q.node=id;q.op=op;q.ref=(will_mem_ref_t){.address=va,.generation=gen};q.length=n;
    q.request=request;q.arg=arg;q.query=query;q.start=esp_timer_get_time();
    will_status_t s=will_runtime_post(rt,action,NULL);
    if(s!=WILL_OK){
        printf("KDATA POST node=%u status=%d us=%lld\n",q.node,(int)s,elapsed());end();
    }
    return true;
}
