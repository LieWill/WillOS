#include "willos/port/flash_gate.h"
#include "esp_attr.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

/* A binary semaphore is intentional: the DMA completion ISR releases a
 * gate acquired by its submitter. Once initialized it is never destroyed.
 * If a transfer times out, the gate stays closed until a late completion;
 * other callers fail boundedly rather than accessing cache-off memory. */
static DRAM_ATTR StaticSemaphore_t storage;
static DRAM_ATTR SemaphoreHandle_t gate;
static DRAM_ATTR portMUX_TYPE init_lock = portMUX_INITIALIZER_UNLOCKED;

bool will_port_flash_gate_enter(void) {
    if (xPortInIsrContext() || !xPortCanYield()) return false;
    portENTER_CRITICAL(&init_lock);
    if (!gate) {
        gate = xSemaphoreCreateBinaryStatic(&storage);
        if (gate) xSemaphoreGive(gate);
    }
    SemaphoreHandle_t h = gate;
    portEXIT_CRITICAL(&init_lock);
    TickType_t wait = pdMS_TO_TICKS(150);
    return h && xSemaphoreTake(h, wait ? wait : 1) == pdTRUE;
}
void will_port_flash_gate_leave(void) {
    BaseType_t ok = xSemaphoreGive(gate);
    configASSERT(ok == pdTRUE);
    (void)ok;
}
bool will_port_flash_gate_leave_from_isr(void) {
    BaseType_t ready = pdFALSE;
    BaseType_t ok = xSemaphoreGiveFromISR(gate, &ready);
    configASSERT(ok == pdTRUE);
    (void)ok;
    return ready == pdTRUE;
}
