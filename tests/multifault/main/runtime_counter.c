/* Fixture only; identical clock units/data type to ESP-IDF 6.1 RISC-V
 * xPortGetRunTimeCounterValue with CONFIG_FREERTOS...USING_ESP_TIMER.
 * The SDK helper itself resides in Flash; scheduler calls during cache-off
 * must reach only the verified IRAM timer path. Check actual final ELF. */
#include "sdkconfig.h"
#include "esp_attr.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#if !CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS || !CONFIG_FREERTOS_RUN_TIME_STATS_USING_ESP_TIMER || !CONFIG_ESP_TIMER_IN_IRAM
#error "this fixture needs the exact IRAM ESP timer based FreeRTOS CPU accounting"
#endif
_Static_assert(sizeof(configRUN_TIME_COUNTER_TYPE)==sizeof(uint64_t),"64-bit CPU runtime clock");
configRUN_TIME_COUNTER_TYPE IRAM_ATTR __wrap_xPortGetRunTimeCounterValue(void)
{
    return (configRUN_TIME_COUNTER_TYPE)esp_timer_get_time();
}
