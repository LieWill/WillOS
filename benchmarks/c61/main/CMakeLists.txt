idf_component_register(SRCS "suite.c" INCLUDE_DIRS "."
    PRIV_REQUIRES esp_app_format esp_mm spi_flash will_wcode will_net will_runtime will_member esp_timer esp_wifi)
target_compile_definitions(${COMPONENT_LIB} PRIVATE BENCH_NODE=${BENCH_NODE})
