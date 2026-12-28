idf_component_register(SRCS "src/port.c" INCLUDE_DIRS "include"
                       REQUIRES esp_partition
                       PRIV_REQUIRES esp_hw_support spi_flash heap)

if(CONFIG_WILL_WCODE_ASYNC_DMA)
    target_sources(${COMPONENT_LIB} PRIVATE src/flash_gate.c)
endif()
