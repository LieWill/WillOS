// Compile the real firmware flash_gate.c against this minimal FreeRTOS mock.
// This validates the software lifetime contract, not actual ISR/SDK timing.
#include "willos/port/flash_gate.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include <assert.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>

static bool in_isr, may_yield = true, request_yield, expect_assert;
static unsigned created, takes, task_gives, isr_gives, critical_depth, tick_ms = 10;
static TickType_t last_wait;
static jmp_buf assertion;

TickType_t flash_gate_fake_ticks(unsigned ms) {
    assert(ms == 150);
    return ms / tick_ms;
}
void flash_gate_fake_enter(portMUX_TYPE *mux) {
    assert(!in_isr && mux && !mux->locked);
    mux->locked = true;
    ++critical_depth;
}
void flash_gate_fake_leave(portMUX_TYPE *mux) {
    assert(!in_isr && mux && mux->locked && critical_depth == 1);
    mux->locked = false;
    --critical_depth;
}
void flash_gate_fake_assert(void) {
    if (expect_assert)
        longjmp(assertion, 1);
    abort();
}
bool xPortInIsrContext(void) { return in_isr; }
bool xPortCanYield(void) { return may_yield; }

SemaphoreHandle_t xSemaphoreCreateBinaryStatic(StaticSemaphore_t *storage) {
    assert(storage && critical_depth == 1 && !in_isr && !created);
    ++created;
    storage->count = 0;
    return storage;
}
BaseType_t xSemaphoreTake(SemaphoreHandle_t sem, TickType_t wait) {
    assert(sem && !critical_depth && !in_isr && may_yield);
    ++takes;
    last_wait = wait;
    if (!sem->count)
        return pdFALSE; // model waiting exactly wait ticks and then timeout
    assert(sem->count == 1);
    --sem->count;
    return pdTRUE;
}
BaseType_t xSemaphoreGive(SemaphoreHandle_t sem) {
    assert(sem && !in_isr);
    ++task_gives;
    if (sem->count)
        return pdFALSE;
    ++sem->count;
    return pdTRUE;
}
BaseType_t xSemaphoreGiveFromISR(SemaphoreHandle_t sem, BaseType_t *ready) {
    assert(sem && in_isr && ready && !critical_depth);
    ++isr_gives;
    if (sem->count)
        return pdFALSE;
    ++sem->count;
    *ready = request_yield ? pdTRUE : pdFALSE;
    return pdTRUE;
}

static void reject_double_leave(bool isr) {
    in_isr = isr;
    expect_assert = true;
    if (!setjmp(assertion)) {
        if (isr)
            (void)will_port_flash_gate_leave_from_isr();
        else
            will_port_flash_gate_leave();
        abort(); // a second give must not silently over-release
    }
    expect_assert = false;
    in_isr = false;
}

int main(void) {
    /* Invalid contexts cannot initialize, acquire or wait. */
    in_isr = true;
    assert(!will_port_flash_gate_enter());
    in_isr = false;
    may_yield = false;
    assert(!will_port_flash_gate_enter());
    assert(!created && !takes && !task_gives && !isr_gives);
    may_yield = true;

    /* First valid caller lazily creates once, initializes and takes. */
    assert(will_port_flash_gate_enter());
    assert(created == 1 && task_gives == 1 && takes == 1 && last_wait == 15);

    /* Model an accepted DMA whose submitter timed out. The gate must remain
     * acquired through repeated attempts; each other task waits boundedly. */
    for (unsigned i = 0; i < 3; ++i) {
        assert(!will_port_flash_gate_enter());
        assert(last_wait == 15 && task_gives == 1 && !isr_gives);
    }
    tick_ms = 1000; // pdMS_TO_TICKS(150) rounds down to zero
    assert(!will_port_flash_gate_enter());
    assert(last_wait == 1);
    assert(created == 1 && takes == 5);

    /* Late RX EOF releases on behalf of the submitter, and propagates a
     * higher-priority task wake to the driver. No second release is legal. */
    in_isr = true;
    request_yield = true;
    assert(will_port_flash_gate_leave_from_isr());
    in_isr = false;
    reject_double_leave(true);
    assert(will_port_flash_gate_enter());
    assert(created == 1 && takes == 6 && last_wait == 1);
    will_port_flash_gate_leave();
    reject_double_leave(false);

    /* A normal task leave and an ISR release without waking a higher task
     * both restore exactly one permit. */
    assert(will_port_flash_gate_enter());
    in_isr = true;
    request_yield = false;
    assert(!will_port_flash_gate_leave_from_isr());
    in_isr = false;
    assert(will_port_flash_gate_enter());
    assert(created == 1 && critical_depth == 0 && takes == 8);
    will_port_flash_gate_leave();

    puts("flash gate host lifetime PASS (mock FreeRTOS, no hardware timing)");
    return 0;
}
