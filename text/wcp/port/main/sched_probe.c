#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "willos/sched/scheduler.h"
#include <stdio.h>

static uint32_t worker(will_sched_control_t *control, void *ctx) {
    (void)ctx;
    while (will_sched_checkpoint(control))
        vTaskDelay(1);
    return 42;
}

static void expect(will_sched_t *scheduler, will_local_thread_t id,
                   will_local_state_t expected) {
    for (unsigned i = 0; i < 50; ++i) {
        will_local_state_t state;
        uint32_t result = 0;
        ESP_ERROR_CHECK(will_sched_query(scheduler, id, &state, &result) ==
                                WILL_OK
                            ? ESP_OK
                            : ESP_FAIL);
        if (state == expected) {
            if (state == WILL_THREAD_CANCELLED)
                ESP_ERROR_CHECK(result == 42 ? ESP_OK : ESP_FAIL);
            return;
        }
        vTaskDelay(1);
    }
    ESP_ERROR_CHECK(ESP_ERR_TIMEOUT);
}

void check_scheduler(void) {
    will_sched_t *scheduler = will_sched_create();
    ESP_ERROR_CHECK(scheduler ? ESP_OK : ESP_ERR_NO_MEM);
    const will_sched_requirements_t need = {.stack_bytes = 3072,
                                            .max_load_permille = 1000};
    will_local_thread_t id;
    ESP_ERROR_CHECK(
        will_sched_spawn(scheduler, &need, 0, 2, worker, NULL, &id) == WILL_OK
            ? ESP_OK
            : ESP_FAIL);
    vTaskDelay(2);
    ESP_ERROR_CHECK(will_sched_pause(scheduler, id) == WILL_OK ? ESP_OK
                                                               : ESP_FAIL);
    expect(scheduler, id, WILL_THREAD_PAUSED);
    ESP_ERROR_CHECK(will_sched_resume(scheduler, id) == WILL_OK ? ESP_OK
                                                                : ESP_FAIL);
    expect(scheduler, id, WILL_THREAD_RUNNING);
    ESP_ERROR_CHECK(will_sched_destroy(scheduler) == WILL_ERR_BUSY ? ESP_OK
                                                                   : ESP_FAIL);
    ESP_ERROR_CHECK(will_sched_cancel(scheduler, id) == WILL_OK ? ESP_OK
                                                                : ESP_FAIL);
    expect(scheduler, id, WILL_THREAD_CANCELLED);
    ESP_ERROR_CHECK(will_sched_reap(scheduler, id) == WILL_OK ? ESP_OK
                                                              : ESP_FAIL);
    will_sched_resources_t resources;
    ESP_ERROR_CHECK(will_sched_sample(scheduler, 0, &resources) == WILL_OK
                        ? ESP_OK
                        : ESP_FAIL);
    vTaskDelay(pdMS_TO_TICKS(150));
    ESP_ERROR_CHECK(will_sched_sample(scheduler, 0, &resources) == WILL_OK
                        ? ESP_OK
                        : ESP_FAIL);
    ESP_ERROR_CHECK(resources.free_slots == WILL_SCHED_MAX_TASKS &&
                            resources.load_valid
                        ? ESP_OK
                        : ESP_FAIL);
    printf("port,sched_snapshot,%lu,%lu,%u\n",
           (unsigned long)resources.free_ram,
           (unsigned long)resources.system_tasks,
           (unsigned)resources.load_permille);
    ESP_ERROR_CHECK(will_sched_destroy(scheduler) == WILL_OK ? ESP_OK
                                                             : ESP_FAIL);
    puts("port,scheduler,PASS");
}
