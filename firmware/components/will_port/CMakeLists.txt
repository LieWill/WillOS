idf_component_register(SRCS "src/port.c" INCLUDE_DIRS "include"
                       REQUIRES esp_partition
                       PRIV_REQUIRES esp_hw_support spi_flash heap)
