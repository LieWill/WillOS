if(IDF_TARGET STREQUAL "esp32c61")
    set(code_arch riscv)
endif()
idf_component_register(SRCS "src/pages.c" "src/footer.c" "src/stub.c" "src/wcp_adapter.c" "src/catalog.c" "src/elf.c" "src/integrity.c" "src/relocation.c" "src/cache.c" "src/mapping.c"
                       INCLUDE_DIRS "include" REQUIRES will_common will_rpc will_port PRIV_REQUIRES app_update esp_mm esp_rom esp_timer hal mbedtls esp_driver_dma efuse ${code_arch})
if(CONFIG_WILL_CODE_FAULT AND CONFIG_WILL_PMA_WINDOW AND NOT CONFIG_WILL_CODE_TRAP)
    message(FATAL_ERROR "Data PMA requires shared trap code paging")
endif()
if(CONFIG_WILL_CODE_FAULT)
    target_sources(${COMPONENT_LIB} PRIVATE src/code_fault.c)
    target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=xt_unhandled_exception")
endif()

if(CONFIG_WILL_WCODE_ASYNC_DMA)
    target_sources(${COMPONENT_LIB} PRIVATE src/dma_bounce.c)
endif()

if(CONFIG_WILL_C61_MMU_16K)
    if(NOT CONFIG_MMU_PAGE_SIZE STREQUAL "0x4000" AND NOT CONFIG_MMU_PAGE_SIZE STREQUAL "16384")
        message(FATAL_ERROR "WILL_C61_MMU_16K requires real 16 KiB ESP-IDF MMU patch; see tools/prepare-c61-sdk.sh")
    endif()
    if(CONFIG_WILL_CODE_TRAP)
        # The ESP-IDF base C61 patch alone still reserves the 64 KiB window.
        # Demand the narrow 16 KiB alias and PMP supplement before linking.
        set(will_sdk_root "$ENV{IDF_PATH}")
        file(STRINGS "${will_sdk_root}/components/esp_mm/esp_mmu_map.c"
            will_trap16_guard REGEX "^#define WILL_CODE_GUARD_PA +0x2ec000u")
        file(STRINGS "${will_sdk_root}/components/esp_hw_support/port/esp32c61/cpu_region_protect.c"
            will_trap16_pmp REGEX "PMPADDR_NAPOT[(]0x42780000u, 0x42800000u[)]")
        if(NOT will_trap16_guard OR NOT will_trap16_pmp)
            message(FATAL_ERROR "16 KiB hardware trap requires ESP-IDF v6.1.1 with C61, MMU16 and trap16 SDK patches; see tools/prepare-c61-sdk.sh")
        endif()
    endif()
    if((CONFIG_WILL_CODE_FAULT AND NOT CONFIG_WILL_CODE_TRAP) OR CONFIG_WILL_PMA_WINDOW OR CONFIG_WILL_PMA_BUDDY)
        message(FATAL_ERROR "16 KiB requires shared code trap for fault mode; PMA remains unsupported")
    endif()
endif()

if(IDF_TARGET STREQUAL "esp32c61" AND NOT CONFIG_WILL_C61_MMU_16K)
    if(NOT CONFIG_MMU_PAGE_SIZE STREQUAL "0x10000" AND NOT CONFIG_MMU_PAGE_SIZE STREQUAL "65536")
        message(FATAL_ERROR "C61 64 KiB rollback requires real 64 KiB MMU geometry")
    endif()
endif()
