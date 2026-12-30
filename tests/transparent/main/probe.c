/*
 * Standalone experimental probe, no WCP/NVS/Flash erase or program.
 * Enter only by serial RUN. Existing dedicated zero guard is optional.
 * Only a reserved heap allocation is ever changed.
 */
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_mmu_map.h"
#include "esp_partition.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "riscv/csr.h"
#include "riscv/rvruntime-frames.h"
#include "sdkconfig.h"
#include "soc/soc.h"
#include "soc/ext_mem_defs.h"
#include "hal/mmu_ll.h"
#include <stdlib.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

_Static_assert(CONFIG_MMU_PAGE_SIZE==16384,"probe requires real 16 KiB MMU");
enum { SUB=4096, SIZE=16384, DENY=PMA_NAPOT|PMA_EN, ALLOW=DENY|PMA_R|PMA_W };
static uint8_t *buffer;
static TaskHandle_t task;
static volatile unsigned expected,faults,mode;
static volatile uintptr_t at,expected_pc;
static volatile uint32_t before;
static RvExcFrame saved;
static bool armed;
static inline unsigned enter(void) {
    unsigned old;
    asm volatile("csrrci %0, mstatus, 8":"=r"(old)::"memory");return old;
}
static inline void leave(unsigned old) {
    if(old&8) asm volatile("csrsi mstatus, 8":::"memory");
}
#define REG(N) case N: RV_WRITE_CSR(CSR_PMACFG(N),0); \
    if(RV_READ_CSR(CSR_PMACFG(N))) return false; \
    RV_WRITE_CSR(CSR_PMAADDR(N),addr); RV_WRITE_CSR(CSR_PMACFG(N),cfg); \
    return RV_READ_CSR(CSR_PMACFG(N))==cfg && (!cfg || RV_READ_CSR(CSR_PMAADDR(N))==addr)
static bool IRAM_ATTR set(unsigned n,uintptr_t base,unsigned size,unsigned cfg) {
    uint32_t addr=cfg?((base|(size/2-1))>>2):0;
    asm volatile("fence iorw,iorw":::"memory");
    switch(n) {REG(7);REG(12);REG(13);REG(14);default:return false;}
}
#undef REG
static bool clear(void) {
    unsigned s=enter(); bool ok=set(7,0,0,0)&&set(12,0,0,0)&&set(13,0,0,0)&&set(14,0,0,0);
    asm volatile("fence iorw,iorw":::"memory"); leave(s);return ok;
}
static bool allow(unsigned n,unsigned sub) {
    unsigned s=enter(); bool ok=set(n,(uintptr_t)buffer+sub*SUB,SUB,ALLOW);
    asm volatile("fence iorw,iorw":::"memory");leave(s);return ok;
}
/* Explicit RV32 instruction widths; negative probe intentionally skips
 * precisely the one assembly instruction. Positive store retry instead
 * returns to the same PC only via an ordinary task trampoline. */
extern char probe_restore[];
void __attribute__((noinline,used)) probe_resume(void) {
    if(!allow(13,1)) abort();
    before=*(volatile uint32_t *)at;
    mode=3;
}
static void IRAM_ATTR __attribute__((naked)) gate(void) {
    asm volatile("call probe_resume\n.global probe_restore\nprobe_restore: ecall\nunimp\n");
}
extern void __real_xt_unhandled_exception(void *);
void IRAM_ATTR __wrap_xt_unhandled_exception(void *ptr) {
    RvExcFrame *f=ptr;
    if(armed && !xPortInIsrContext() && xTaskGetCurrentTaskHandle()==task) {
        if(mode==3 && f->mcause==11 && (uintptr_t)f->mepc==(uintptr_t)probe_restore && f->sp==saved.sp) {
            *f=saved;mode=0;return;
        }
        if(mode && mode!=3 && f->mcause==expected &&
           (uintptr_t)f->mepc==expected_pc &&
           (expected==2 || (uintptr_t)f->mtval==at)) {
            ++faults;
            if(mode==2) { saved=*f; f->mepc=(uintptr_t)gate; return; }
            /* expected code page is deliberately illegal; return to caller.
             * This is classification, not a full WCODE fault recovery. */
            f->mepc=expected==2?f->ra:f->mepc+4;
            mode=0;return;
        }
    }
    __real_xt_unhandled_exception(ptr);
}
/* Each function starts with the exact four-byte faultable instruction.
 * The following ret makes the explicit negative skip unambiguous. */
#define LOAD(NAME,OP) \
    static uint32_t __attribute__((naked,noinline,used)) NAME(uintptr_t addr __attribute__((unused))) { \
        asm volatile(".option push; .option norvc; " #OP " a0,0(a0); ret; .option pop"); \
    }
#define STORE(NAME,OP) \
    static void __attribute__((naked,noinline,used)) NAME(uintptr_t addr __attribute__((unused)), \
                                                   uint32_t value __attribute__((unused))) { \
        asm volatile(".option push; .option norvc; " #OP " a1,0(a0); ret; .option pop"); \
    }
LOAD(load_b,lbu) LOAD(load_h,lhu) LOAD(load_w,lw)
STORE(store_b,sb) STORE(store_h,sh) STORE(store_w,sw)
#undef LOAD
#undef STORE
static void probe_access(unsigned cause,uintptr_t target,unsigned width,bool retry) {
    at=target;expected=cause;mode=retry?2:1;
    if(cause==5) {
        uint32_t (*fn)(uintptr_t)=width==1?load_b:width==2?load_h:load_w;
        expected_pc=(uintptr_t)fn;
        (void)fn(target);
    } else {
        void (*fn)(uintptr_t,uint32_t)=width==1?store_b:width==2?store_h:store_w;
        expected_pc=(uintptr_t)fn;
        fn(target,0x12345678);
    }
}
static bool code_guard(void) {
    const esp_partition_t *part=esp_partition_find_first(ESP_PARTITION_TYPE_DATA,0x41,"will_trap16");
    if(!part || part->address!=0x2ec000 || part->size!=SIZE || part->encrypted) return false;
    uint8_t b[256];
    for(unsigned k=0;k<SIZE;k+=sizeof(b)) {
        if(esp_partition_read(part,k,b,sizeof(b))!=ESP_OK) return false;
        for(unsigned i=0;i<sizeof(b);++i) if(b[i]) return false;
    }
    void *mapped=NULL;
    uintptr_t va=0x42780000;
    if(esp_mmu_map_virt(va,part->address,SIZE,MMU_TARGET_FLASH0,MMU_MEM_CAP_EXEC|MMU_MEM_CAP_READ,
                       ESP_MMU_MMAP_FLAG_PADDR_SHARED,&mapped)!=ESP_OK) return false;
    if((uintptr_t)mapped!=va) {esp_mmu_unmap(mapped);return false;}
    unsigned n=faults; at=va;expected_pc=va;expected=2;mode=1;
    ((void (*)(void))va)();
    bool ok=mode==0 && faults==n+1;
    return esp_mmu_unmap(mapped)==ESP_OK && ok;
}
static bool run(void) {
    unsigned actual=(unsigned)mmu_ll_get_page_size(0);
    if(actual!=SIZE || SOC_MMU_ENTRY_NUM!=512) {
        printf("WILL_PROBE SKIP GEOMETRY actual=%u entries=%u\n",actual,(unsigned)SOC_MMU_ENTRY_NUM);
        return false;
    }
#define DUMP(N) printf("WILL_PROBE REG %u pma_cfg=%08lx pma_addr=%08lx pmp_cfg=%02lx pmp_addr=%08lx\n", \
                      (unsigned)N,(unsigned long)RV_READ_CSR(CSR_PMACFG(N)), \
                      (unsigned long)RV_READ_CSR(CSR_PMAADDR(N)), \
                      (unsigned long)PMP_ENTRY_CFG_READ(N),(unsigned long)PMP_ENTRY_ADDR_READ(N))
    DUMP(0);DUMP(1);DUMP(2);DUMP(3);DUMP(4);DUMP(5);DUMP(6);DUMP(7);
    DUMP(8);DUMP(9);DUMP(10);DUMP(11);DUMP(12);DUMP(13);DUMP(14);DUMP(15);
#undef DUMP
    size_t free_flash=0,free_psram=0;
    esp_err_t fl=esp_mmu_map_get_max_consecutive_free_block_size(
        MMU_MEM_CAP_EXEC|MMU_MEM_CAP_READ,MMU_TARGET_FLASH0,&free_flash);
    esp_err_t ps=esp_mmu_map_get_max_consecutive_free_block_size(
        MMU_MEM_CAP_READ|MMU_MEM_CAP_WRITE,MMU_TARGET_PSRAM0,&free_psram);
    printf("WILL_PROBE BUDGET mmu=%u entries=%u free_flash=%u/%d free_psram=%u/%d\n",
           actual,(unsigned)SOC_MMU_ENTRY_NUM,
           (unsigned)free_flash,(int)fl,(unsigned)free_psram,(int)ps);
    esp_mmu_map_dump_mapped_blocks(stdout);
    if(RV_READ_CSR(CSR_PMACFG(15))!=(PMA_NAPOT|PMA_L|PMA_EN|PMA_R|PMA_W|PMA_X) ||
       RV_READ_CSR(CSR_PMAADDR(15))!=((SOC_IROM_LOW|((SOC_IROM_HIGH-SOC_IROM_LOW)/2-1))>>2) ||
       RV_READ_CSR(CSR_PMACFG(7)) || RV_READ_CSR(CSR_PMACFG(12)) ||
       RV_READ_CSR(CSR_PMACFG(13)) || RV_READ_CSR(CSR_PMACFG(14)) ||
       RV_READ_CSR(CSR_PMAADDR(7)) || RV_READ_CSR(CSR_PMAADDR(12)) ||
       RV_READ_CSR(CSR_PMAADDR(13)) || RV_READ_CSR(CSR_PMAADDR(14))) {
        puts("WILL_PROBE SKIP PMA_LAYOUT");return false;
    }
    buffer=heap_caps_aligned_alloc(SIZE,SIZE,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    if(!buffer){puts("WILL_PROBE SKIP HEAP");return false;}
    esp_paddr_t pa;mmu_target_t target;
    if(esp_mmu_vaddr_to_paddr(buffer,&pa,&target)!=ESP_OK || target!=MMU_TARGET_PSRAM0 ||
       pa%SIZE || (uintptr_t)buffer%SIZE) {
        heap_caps_free(buffer);puts("WILL_PROBE SKIP MAP");return false;
    }
    printf("WILL_PROBE MAP size=%u va=%08lx pa=%08lx\n",SIZE,(unsigned long)buffer,(unsigned long)pa);
    for(unsigned i=0;i<SIZE/4;++i)((volatile uint32_t*)buffer)[i]=0xfeedbeef;
    unsigned saved_int=enter();bool ok=set(14,(uintptr_t)buffer,SIZE,DENY)&&
        set(7,(uintptr_t)buffer,SUB,ALLOW)&&set(12,(uintptr_t)buffer+2*SUB,SUB,ALLOW);
    asm volatile("fence iorw,iorw":::"memory");leave(saved_int);
    if(!ok){if(!clear())abort();heap_caps_free(buffer);puts("WILL_PROBE SKIP CSR");return false;}
    armed=true; task=xTaskGetCurrentTaskHandle();
    bool all=true;
    for(unsigned page=0;page<4;++page)
        for(unsigned width=1;width<=4;width*=2)
            for(unsigned end=0;end<2;++end) {
                uintptr_t addr=(uintptr_t)buffer+page*SUB+(end?SUB-width:0);
                for(unsigned cause=5;cause<=7;cause+=2) {
                    unsigned n=faults;
                    probe_access(cause,addr,width,false);
                    bool denied=page&1;
                    if(faults!=n+(denied?1:0) || (mode==0)!=denied) all=false;
                    mode=0;
                }
            }
    bool guard=code_guard();
    if(!guard)puts("WILL_PROBE SKIP CODE_GUARD (read-only; no automatic erase)");
    unsigned n=faults;
    probe_access(7,(uintptr_t)buffer+SUB+16,4,true);
    all=all && mode==0 && faults==n+1 && before==0xfeedbeef &&
        *(volatile uint32_t*)(buffer+SUB+16)==0x12345678;
    armed=false;
    if(!clear()) abort();
    heap_caps_free(buffer);
    printf("WILL_PROBE %s DATA faults=%u guard=%u before=%08lx\n",
           all?"PASS":"FAIL",faults,guard,(unsigned long)before);
    if(all&&guard)puts("WILL_PROBE PASS COMBINED");
    return all&&guard;
}
void app_main(void) {
    puts("WILL_PROBE READY type RUN (no automatic test)");
    char line[16]; unsigned n=0;
    for(;;) {
        int c=getchar();
        if(c<0){vTaskDelay(pdMS_TO_TICKS(20));continue;}
        if(c=='\r'||c=='\n') {
            line[n]=0;
            if(n==3 && line[0]=='R' && line[1]=='U' && line[2]=='N'){run();return;}
            n=0;
        }else if(n+1<sizeof(line)) line[n++]=(char)c;
    }
}
