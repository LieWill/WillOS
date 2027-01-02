idf_component_register(SRCS "multi.c" "runtime_counter.c" INCLUDE_DIRS "." REQUIRES will_common will_dsync will_runtime will_mm will_net will_wdsm esp_timer esp_hw_support esp_mm)

# This fixture enables the same 64-bit SDK ESP-timer runtime accounting.
# Keep the scheduler-facing adapter in IRAM (upstream adapter is Flash).
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=xPortGetRunTimeCounterValue")
