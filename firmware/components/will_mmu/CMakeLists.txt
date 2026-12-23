if(IDF_TARGET STREQUAL "esp32c61")
    set(pma_arch riscv)
endif()
idf_component_register(SRCS "src/window.c" INCLUDE_DIRS "include"
    PRIV_REQUIRES esp_mm heap soc ${pma_arch})
if(CONFIG_WILL_PMA_WINDOW)
    target_sources(${COMPONENT_LIB} PRIVATE "src/pma.c")
endif()
