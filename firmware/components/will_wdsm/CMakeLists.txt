if(IDF_TARGET STREQUAL "esp32c61")
    set(pma_arch riscv)
endif()
idf_component_register(SRCS "src/ownership.c" "src/wcp_adapter.c" "src/certificate.c" "src/memory.c" "src/memory_wire.c" "src/cache.c"
                       INCLUDE_DIRS "include" REQUIRES will_mmu will_mm will_gaddr will_rpc PRIV_REQUIRES ${pma_arch})
if(CONFIG_WILL_PMA_WINDOW)
    target_sources(${COMPONENT_LIB} PRIVATE "src/fault.c")
    target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=xt_unhandled_exception")
endif()
