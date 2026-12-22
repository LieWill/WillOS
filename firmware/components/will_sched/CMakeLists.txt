idf_component_register(SRCS "src/placement.c" "src/freertos_tasks.c"
                       INCLUDE_DIRS "include" REQUIRES will_common
                       PRIV_REQUIRES esp_hw_support freertos heap esp_timer)
