idf_component_register(SRCS "bench.c" "recorder.c" "../../multifault/main/runtime_counter.c" INCLUDE_DIRS "." REQUIRES will_runtime will_dsync will_net will_wdsm esp_timer esp_hw_support)

target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=xPortGetRunTimeCounterValue")
