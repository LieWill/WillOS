if(IDF_TARGET STREQUAL "esp32c61")
    set(pair_deps esp_mm riscv esp_hw_support)
endif()
idf_component_register(SRCS "src/local.c" "src/page_pool.c" INCLUDE_DIRS "include" PRIV_REQUIRES heap ${pair_deps})

if(CONFIG_WILL_TEST_DUAL_GUARD OR CONFIG_WILL_WDSM_TRANSPARENT_PAGES)
    target_sources(${COMPONENT_LIB} PRIVATE "src/pair_guard.c")
endif()
