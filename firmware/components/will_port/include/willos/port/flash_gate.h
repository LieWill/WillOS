#pragma once
#include <stdbool.h>
#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif

/* Experimental WCODE asynchronous PSRAM DMA shares the main SPI/cache
 * bus with Flash. This is an application-layer gate, not an SDK lock.
 * All application/OTA/other raw SPI1/Flash/cache-off users must honor it
 * while this profile is on. Enter from task context, no recursive entry,
 * do not wait on remote/network work while held. A failed enter must not
 * start a Flash operation. Normally leave from the task; an accepted
 * asynchronous DMA transfers responsibility to its completion ISR. */
#if defined(CONFIG_WILL_WCODE_ASYNC_DMA) && CONFIG_WILL_WCODE_ASYNC_DMA
bool will_port_flash_gate_enter(void);
void will_port_flash_gate_leave(void);
bool will_port_flash_gate_leave_from_isr(void);
#else
static inline __attribute__((always_inline)) bool will_port_flash_gate_enter(void) { return true; }
static inline __attribute__((always_inline)) void will_port_flash_gate_leave(void) {}
static inline __attribute__((always_inline)) bool will_port_flash_gate_leave_from_isr(void) { return false; }
#endif
