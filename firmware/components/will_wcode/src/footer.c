#include "footer_internal.h"
#include "willos/common/endian.h"
#include <string.h>
#include <limits.h>

/* Format v2, independent of the wire identity. Tail offsets in bytes. */
enum { MAGIC=0x32464357, FORMAT=3, HASH_PADDED=1, CRC_AT=120, COMMIT_AT=124 };
#define COMMITTED UINT32_C(0x54494d43)
static uint32_t crc(const uint8_t *p, unsigned n) {
    uint32_t c=UINT32_MAX;
    while(n--) {
        c^=*p++;
        for(unsigned i=0;i<8;++i) c=(c>>1)^(UINT32_C(0xedb88320)&(0u-(c&1u)));
    }
    return ~c;
}
static bool valid_args(const will_code_backend_t *io,unsigned addr,
                       const will_code_page_t *p,uint8_t *scratch) {
    return (unsigned)WILL_CODE_SIZE==WILL_FOOTER_PAGE && io && io->read && p && scratch &&
           addr%WILL_FOOTER_PAGE==0 && addr<=UINT_MAX-WILL_FOOTER_PAGE &&
           p->unit.abi==1 && p->unit.byte_size &&
           p->unit.byte_size<=WILL_FOOTER_LIMIT &&
           p->unit.logical_address<=UINT32_MAX &&
           p->unit.logical_address%WILL_FOOTER_PAGE==0;
}
static void encode(uint8_t *f,const will_code_page_t *p) {
    memset(f,0,WILL_FOOTER_SIZE);
    will_write_le(f,MAGIC,4); will_write_le(f+4,FORMAT,2);
    will_write_le(f+6,p->unit.abi,2);will_write_le(f+8,p->unit.byte_size,4);
    will_write_le(f+12,HASH_PADDED,2);
    memcpy(f+16,p->unit.sha256,32); memcpy(f+48,p->layout,32);
    will_write_le(f+80,p->unit.logical_address,4);
    will_write_le(f+84,p->unit.id,4);will_write_le(f+88,p->unit.version,4);
    will_write_le(f+92,p->unit.provider,4);
    memcpy(f+96,p->unit.build_id,sizeof p->unit.build_id);
    will_write_le(f+CRC_AT,crc(f,CRC_AT),4);
    will_write_le(f+COMMIT_AT,COMMITTED,4);
}
static bool prefix_valid(const uint8_t *s,const will_code_page_t *p) {
    for(unsigned i=p->unit.byte_size;i<WILL_FOOTER_OFFSET;++i)
        if(s[i]) return false;
    return will_wcode_page_matches_digest(p,s,p->unit.byte_size);
}
will_status_t will_wcode_footer_verify(const will_code_backend_t *io,
    unsigned addr,const will_code_page_t *p,uint8_t *scratch) {
    if (!valid_args(io,addr,p,scratch)) return WILL_ERR_INVALID;
    if (!io->read(io->ctx,addr,scratch,WILL_FOOTER_PAGE)) return WILL_ERR_IO;
    return will_wcode_footer_validate_image(p,scratch);
}
static will_status_t validate_image(const will_code_page_t *p,const uint8_t *slot,bool retired) {
    if ((unsigned)WILL_CODE_SIZE!=WILL_FOOTER_PAGE || !p || !slot ||
        p->unit.abi!=1 || !p->unit.byte_size || p->unit.byte_size>WILL_FOOTER_LIMIT ||
        p->unit.logical_address>UINT32_MAX || p->unit.logical_address%WILL_FOOTER_PAGE)
        return WILL_ERR_INVALID;
    uint8_t expected[WILL_FOOTER_SIZE];encode(expected,p);
    if(retired)memset(expected+COMMIT_AT,0,4);
    if (memcmp(slot+WILL_FOOTER_OFFSET,expected,sizeof expected) || !prefix_valid(slot,p))
        return WILL_ERR_REJECTED;
    return WILL_OK;
}
will_status_t will_wcode_footer_validate_image(const will_code_page_t *p,const uint8_t *slot) {
    return validate_image(p,slot,false);
}
will_status_t will_wcode_footer_validate_retired_image(const will_code_page_t *p,const uint8_t *slot) {
    return validate_image(p,slot,true);
}
/* Caller has independently authenticated the source and proven the entire
 * physical slot blank. The staging storage is exclusively owned until all
 * physical readbacks conclude. Never expose the page before final marker. */
static will_status_t program_verified(const will_code_backend_t *io,
    unsigned addr,const will_code_page_t *p,uint8_t *scratch) {
    /* Tail shares RX mapping; the zero guard only prevents fallthrough. */
    memset(scratch+p->unit.byte_size,0,WILL_FOOTER_OFFSET-p->unit.byte_size);
    if (!io->write(io->ctx,addr,scratch,WILL_FOOTER_OFFSET) ||
        !io->read(io->ctx,addr,scratch,WILL_FOOTER_OFFSET) ||
        !prefix_valid(scratch,p)) return WILL_ERR_IO;
    uint8_t footer[WILL_FOOTER_SIZE],check[WILL_FOOTER_SIZE];
    encode(footer,p);
    if (!io->write(io->ctx,addr+WILL_FOOTER_OFFSET,footer,COMMIT_AT) ||
        !io->read(io->ctx,addr+WILL_FOOTER_OFFSET,check,WILL_FOOTER_SIZE) ||
        memcmp(footer,check,COMMIT_AT) ||
        will_read_le(check+COMMIT_AT,4)!=UINT32_MAX) return WILL_ERR_IO;
    if (!io->write(io->ctx,addr+WILL_FOOTER_OFFSET+COMMIT_AT,
                   footer+COMMIT_AT,4)) return WILL_ERR_IO;
    return will_wcode_footer_verify(io,addr,p,scratch);
}


will_status_t will_wcode_footer_install(const will_code_backend_t *io,
    unsigned addr,const will_code_page_t *p,const void *payload,uint8_t *scratch) {
    if (!valid_args(io,addr,p,scratch) || !io->write || !payload ||
        !will_wcode_page_matches_digest(p,payload,p->unit.byte_size)) return WILL_ERR_INVALID;
    if (!io->read(io->ctx,addr,scratch,WILL_FOOTER_PAGE)) return WILL_ERR_IO;
    for(unsigned i=0;i<WILL_FOOTER_PAGE;++i)
        if (scratch[i]!=UINT8_MAX) return WILL_ERR_BUSY;
    memcpy(scratch,payload,p->unit.byte_size);
    return program_verified(io,addr,p,scratch);
}

will_status_t will_wcode_footer_install_staged(const will_code_backend_t *io,
    unsigned addr,const will_code_page_t *p,uint8_t *staging,
    uint8_t *blank,unsigned blank_bytes) {
    if(!valid_args(io,addr,p,staging)||!io->write||!blank||!blank_bytes||
       blank_bytes>WILL_FOOTER_PAGE||blank_bytes%4)return WILL_ERR_INVALID;
    /* The existing loader transfer buffer is distinct from internal staging.
     * No shared physical slot is modified while checking source identity. */
    uintptr_t a=(uintptr_t)staging,b=(uintptr_t)blank;
    if(a>UINTPTR_MAX-WILL_FOOTER_PAGE||b>UINTPTR_MAX-blank_bytes||
       (a<b+blank_bytes&&b<a+WILL_FOOTER_PAGE))return WILL_ERR_INVALID;
    if(!will_wcode_page_matches_digest(p,staging,p->unit.byte_size))
        return WILL_ERR_REJECTED;
    for(unsigned off=0;off<WILL_FOOTER_PAGE;){
        unsigned n=WILL_FOOTER_PAGE-off;
        if(n>blank_bytes)n=blank_bytes;
        if(!io->read(io->ctx,addr+off,blank,n))return WILL_ERR_IO;
        for(unsigned i=0;i<n;i++)if(blank[i]!=UINT8_MAX)return WILL_ERR_BUSY;
        off+=n;
    }
    /* REJECTED is reserved for the pre-program source digest. A rejected
     * final physical readback may follow a durable marker and is uncertain. */
    will_status_t rc=program_verified(io,addr,p,staging);
    return rc==WILL_ERR_REJECTED?WILL_ERR_IO:rc;
}
