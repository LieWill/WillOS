#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "willos/port/port.h"
#include <stdio.h>
#include <string.h>

void check_scheduler(void);
void check_instruction_paths(void);
static const uint8_t pattern[16] = {0x57, 0x69, 0x6c, 0x6c, 0x4f, 0x53};
static const uint8_t pattern2[16] = {0x43, 0x36, 0x31};

static void check_store(void) {
    will_port_store_t store;
    ESP_ERROR_CHECK(will_port_store_open("will_probe", &store));
    const size_t offset = 16;
    uint8_t readback[sizeof(pattern)];
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        const uint8_t *expected = attempt ? pattern2 : pattern;
        ESP_ERROR_CHECK(
            will_port_store_erase(&store, 0, store.partition->erase_size));
        ESP_ERROR_CHECK(
            will_port_store_write(&store, offset, expected, sizeof(pattern)));
        ESP_ERROR_CHECK(
            will_port_store_read(&store, offset, readback, sizeof(readback)));
        ESP_ERROR_CHECK(memcmp(readback, expected, sizeof(readback)) ? ESP_FAIL
                                                                     : ESP_OK);

        will_port_mapping_t mapping = {0};
        ESP_ERROR_CHECK(
            will_port_store_map(&store, offset, sizeof(readback), &mapping));
        const bool correct =
            memcmp(mapping.data, expected, sizeof(readback)) == 0;
        will_port_store_unmap(&mapping);
        ESP_ERROR_CHECK(correct ? ESP_OK : ESP_FAIL);
    }
    ESP_ERROR_CHECK(
        will_port_store_erase(&store, 0, store.partition->erase_size));
    puts("port,flash_read_write_remap,PASS");
}

static void wait_for_release(void *ctx) {
    TaskHandle_t caller = ctx;
    xTaskNotifyGive(caller);
    uint32_t released = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(5000));
    xTaskNotify(caller, released ? 1 : 0, eSetValueWithOverwrite);
    vTaskDelete(NULL);
}

static void check_block_resume(void) {
    TaskHandle_t worker;
    BaseType_t started = xTaskCreate(wait_for_release, "probe_wait", 2048,
                                     xTaskGetCurrentTaskHandle(), 2, &worker);
    ESP_ERROR_CHECK(started == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000))
                        ? ESP_OK
                        : ESP_ERR_TIMEOUT);
    xTaskNotifyGive(worker);
    uint32_t resumed = 0;
    BaseType_t notified =
        xTaskNotifyWait(0, UINT32_MAX, &resumed, pdMS_TO_TICKS(1000));
    ESP_ERROR_CHECK(notified == pdTRUE && resumed == 1 ? ESP_OK : ESP_FAIL);
    puts("port,task_block_resume,PASS");
}

void app_main(void) {
    will_port_info_t info;
    ESP_ERROR_CHECK(will_port_info(&info));
    printf("port,info,%u,%u,%lu,%zu,%zu\n", (unsigned)info.cores,
           (unsigned)info.revision, (unsigned long)info.flash_bytes,
           info.internal_heap_bytes, info.psram_heap_bytes);
    ESP_ERROR_CHECK(info.flash_bytes == 8 * 1024 * 1024 ? ESP_OK
                                                        : ESP_ERR_INVALID_SIZE);
    uint8_t *psram =
        heap_caps_malloc(4096, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    ESP_ERROR_CHECK(psram ? ESP_OK : ESP_ERR_NO_MEM);
    for (unsigned i = 0; i < 4096; ++i)
        ((volatile uint8_t *)psram)[i] = (uint8_t)(i ^ 0xa5);
    for (unsigned i = 0; i < 4096; ++i)
        ESP_ERROR_CHECK(((volatile uint8_t *)psram)[i] == (uint8_t)(i ^ 0xa5)
                            ? ESP_OK
                            : ESP_FAIL);
    heap_caps_free(psram);
    puts("port,psram,PASS");
    check_store();
    check_block_resume();
    check_scheduler();
    check_instruction_paths();
}
