#include "willos/wcode/footer.h"
#include <assert.h>
#include <openssl/sha.h>
#include <stdio.h>
#include <string.h>

static uint8_t nor[WILL_FOOTER_PAGE],scratch[WILL_FOOTER_PAGE],payload[WILL_FOOTER_LIMIT];
static int fail_call,write_calls;
static unsigned cut;
static bool read_nor(void *ctx,unsigned addr,void *dst,size_t n) {
    (void)ctx;
    if (addr>sizeof(nor)||n>sizeof(nor)-addr) return false;
    memcpy(dst,nor+addr,n);return true;
}
static bool write_nor(void *ctx,unsigned addr,const void *src,size_t n) {
    (void)ctx;
    if (addr>sizeof(nor)||n>sizeof(nor)-addr) return false;
    bool fail=++write_calls==fail_call;
    if(fail&&cut<n)n=cut;
    for(size_t i=0;i<n;++i) {
        uint8_t v=((const uint8_t*)src)[i];
        if ((nor[addr+i]&v)!=v) return false;
        nor[addr+i]&=v;
    }
    return !fail;
}
static will_code_page_t page(void) {
    will_code_page_t p={.unit={.id=1,.provider=1,.abi=1,.version=1,
        .logical_address=WILL_CODE_BASE,.byte_size=WILL_FOOTER_LIMIT}};
    memset(scratch,0,sizeof(scratch));
    memcpy(scratch,payload,sizeof(payload));
    assert(SHA256(scratch,sizeof(scratch),p.unit.sha256));
    memset(p.layout,0x5a,sizeof(p.layout));
    return p;
}
int main(void) {
    for(unsigned i=0;i<sizeof(payload);++i) payload[i]=(uint8_t)(i*13);
    will_code_page_t p=page();
    will_code_backend_t io={.read=read_nor,.write=write_nor};
    for(int stage=1;stage<=3;++stage) {
        /* Cover every commit byte and meaningful prefix/metadata positions. */
        unsigned choices[]={0,1,2,3,4,63,123,124,4096,16256};
        for(unsigned i=0;i<sizeof(choices)/sizeof(choices[0]);++i) {
            memset(nor,0xff,sizeof(nor)); fail_call=stage;write_calls=0;cut=choices[i];
            assert(will_wcode_footer_install(&io,0,&p,payload,scratch)!=WILL_OK);
            will_status_t status=will_wcode_footer_verify(&io,0,&p,scratch);
            /* Backend may return failure after full physical commit. A later
             * reopen independently establishes durability, not the return code. */
            assert((status==WILL_OK)==(stage==3 && cut>=4));
        }
    }
    memset(nor,0xff,sizeof(nor)); fail_call=0;write_calls=0;
    assert(will_wcode_footer_install(&io,0,&p,payload,scratch)==WILL_OK&&write_calls==3);
    assert(will_wcode_footer_verify(&io,0,&p,scratch)==WILL_OK);
    assert(will_wcode_footer_install(&io,0,&p,payload,scratch)==WILL_ERR_BUSY);
    const unsigned altered[]={0,WILL_FOOTER_LIMIT,WILL_FOOTER_OFFSET+16,
                             WILL_FOOTER_OFFSET+120,WILL_FOOTER_PAGE-1};
    for(unsigned i=0;i<sizeof(altered)/sizeof(altered[0]);++i) {
        nor[altered[i]]^=1;
        assert(will_wcode_footer_verify(&io,0,&p,scratch)==WILL_ERR_REJECTED);
        nor[altered[i]]^=1;
    }
    will_code_page_t other=p;other.unit.logical_address+=WILL_FOOTER_PAGE;
    assert(will_wcode_footer_verify(&io,0,&other,scratch)==WILL_ERR_REJECTED);
    other=p;other.unit.byte_size++;
    assert(will_wcode_footer_verify(&io,0,&other,scratch)==WILL_ERR_INVALID);
    puts("footer16 PASS: 30 interrupted commits, corruption, geometry and duplicate install");
}
