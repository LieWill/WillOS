#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef int BaseType_t;
typedef uint32_t TickType_t;
typedef struct { bool locked; } portMUX_TYPE;
#define pdTRUE 1
#define pdFALSE 0
#define portMUX_INITIALIZER_UNLOCKED {false}

/* A configurable mock tick conversion exercises both the normal and
 * minimum-one-tick fallback. */
TickType_t flash_gate_fake_ticks(unsigned ms);
#define pdMS_TO_TICKS(ms) flash_gate_fake_ticks(ms)
void flash_gate_fake_enter(portMUX_TYPE *mux);
void flash_gate_fake_leave(portMUX_TYPE *mux);
#define portENTER_CRITICAL(mux) flash_gate_fake_enter(mux)
#define portEXIT_CRITICAL(mux) flash_gate_fake_leave(mux)
void flash_gate_fake_assert(void);
#define configASSERT(condition) do { if (!(condition)) flash_gate_fake_assert(); } while (0)
