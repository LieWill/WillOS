idf_component_register(SRCS "probe.c" PRIV_REQUIRES esp_mm esp_hw_support esp_partition heap riscv hal)
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=xt_unhandled_exception")
