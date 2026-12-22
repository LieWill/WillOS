idf_component_register(SRCS "src/window.c" INCLUDE_DIRS "include"
    PRIV_REQUIRES esp_mm heap soc riscv)
if(CONFIG_WILL_PMA_WINDOW)
    target_sources(${COMPONENT_LIB} PRIVATE "src/pma.c")
endif()
