#include "willos/mmu/window.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <assert.h>
#include "esp_mmu_map.h"
#include <stdio.h>
void test_pma_transport(void);
void app_main(void) {
    vTaskDelay(pdMS_TO_TICKS(1000));
    puts("TEST buddy");
    will_mmu_window_t w = {0};
    assert(will_mmu_open(&w, CONFIG_WILL_PSRAM_BASE,65536,16));
    unsigned pages[] = {0,2,4,6,1,3,5,7};
    for (unsigned k=0;k<8;k++) {
        unsigned i=pages[k];
        assert(will_frame_bind(&w,i));
        assert(will_mmu_access(&w,i,true));
        *(volatile unsigned *)(w.application+i*65536)=123+i;
        if(k==3) assert(will_pma_stats().allowed==0x54);
    }
    assert(will_pma_stats().allowed==255);
    esp_paddr_t pa[8];
    bool scattered = false;
    for (unsigned i = 0; i < 8; ++i) {
        mmu_target_t target;
        assert(esp_mmu_vaddr_to_paddr(w.application+i*65536,&pa[i],&target)==ESP_OK);
        assert(target == MMU_TARGET_PSRAM0);
        if (i && pa[i] != pa[i-1]+65536) scattered = true;
    }
    printf("frame[0..2]=%lx,%lx,%lx scattered=%d\n",
           (unsigned long)pa[0],(unsigned long)pa[1],(unsigned long)pa[2],scattered);
    assert(scattered);
    assert(will_mmu_access(&w,3,false));
    assert(will_pma_stats().allowed==0xf7);
    for (unsigned i=0;i<8;i++) {
        unsigned value;
        assert(will_mmu_copy(&w,i,0,&value,4,false) && value==123+i);
    }
    assert(will_frame_bind(&w,15));
    assert(will_mmu_access(&w,15,true));
    volatile unsigned *last=(void *)(w.application+16*65536-4);
    *last=0x1234;
    assert(*last==0x1234);
    puts("buddy split PASS");
    will_mmu_close(&w);
    test_pma_transport();
    puts("buddy DONE");
}
