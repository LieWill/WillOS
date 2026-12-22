#include "sdkconfig.h"
#include <stdio.h>

#if CONFIG_WILL_PORT_PROBE_EXEC
#include "esp_cache.h"
#include "willos/port/port.h"

static void execute_flash(void) {
    will_port_store_t store;
    ESP_ERROR_CHECK(will_port_store_open("will_probe", &store));
    const size_t program_size = 32;
    static const uint32_t programs[2][8] = {
        {0x02a00513, 0x00008067}, /* addi a0, zero, 42; ret */
        {0x03600513, 0x00008067}, /* addi a0, zero, 54; ret */
    };
    for (size_t i = 0; i < 2; ++i) {
        ESP_ERROR_CHECK(
            will_port_store_erase(&store, 0, store.partition->erase_size));
        ESP_ERROR_CHECK(
            will_port_store_write(&store, 0, programs[i], program_size));
        const void *mapped = NULL;
        esp_partition_mmap_handle_t handle;
        ESP_ERROR_CHECK(esp_partition_mmap(store.partition, 0, program_size,
                                           ESP_PARTITION_MMAP_INST, &mapped,
                                           &handle));
        ESP_ERROR_CHECK(esp_cache_msync((void *)mapped, program_size,
                                        ESP_CACHE_MSYNC_FLAG_DIR_M2C |
                                            ESP_CACHE_MSYNC_FLAG_TYPE_INST));
        unsigned (*fn)(void) = (unsigned (*)(void))mapped;
        const unsigned result = fn();
        printf("port,exec_mapped,%zu,%p,%u\n", i, mapped, result);
        esp_partition_munmap(handle);
        ESP_ERROR_CHECK(result == (i ? 54u : 42u) ? ESP_OK : ESP_FAIL);
    }
    ESP_ERROR_CHECK(
        will_port_store_erase(&store, 0, store.partition->erase_size));
    puts("port,instruction_remap,PASS");
}
#endif

void check_instruction_paths(void) {
#if CONFIG_WILL_PORT_PROBE_EXEC
    execute_flash();
#endif

#if CONFIG_WILL_PORT_PROBE_FAULT
    puts("port,instruction_fault,BEGIN");
    fflush(stdout);
    /* Force a fetch at a known invalid instruction address. Use the SDK's
     * existing panic path to capture mepc and mcause. */
    __asm__ volatile("jalr zero, 0(zero)" ::: "memory");
#else
    puts("port,instruction_fault_recovery,BLOCKED");
#endif
}
