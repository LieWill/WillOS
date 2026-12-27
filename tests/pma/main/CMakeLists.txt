if(CONFIG_WILL_PMA_BUDDY)
    idf_component_register(SRCS "buddy.c" "transport.c" PRIV_REQUIRES esp_timer mbedtls will_wdsm will_mmu esp_mm)
    return()
endif()
idf_component_register(SRCS "main.c" "transport.c" PRIV_REQUIRES esp_timer mbedtls will_wdsm will_mmu esp_mm
    PRIV_INCLUDE_DIRS "../../../firmware/components/will_wdsm/src")
target_link_libraries(${COMPONENT_LIB} INTERFACE
    "-Wl,--wrap=will_gaddr_query,--wrap=will_gaddr_locate,--wrap=will_vmem_resolve")

if(CONFIG_WILL_CODE_TRAP)
    idf_component_get_property(wcode_lib will_wcode COMPONENT_LIB)
    target_link_libraries(${COMPONENT_LIB} PRIVATE ${wcode_lib})
endif()
