idf_component_register(SRCS "main.c" PRIV_REQUIRES will_wdsm will_mmu
    PRIV_INCLUDE_DIRS "../../../firmware/components/will_wdsm/src")
target_link_libraries(${COMPONENT_LIB} INTERFACE
    "-Wl,--wrap=will_gaddr_query,--wrap=will_gaddr_locate,--wrap=will_vmem_resolve")
