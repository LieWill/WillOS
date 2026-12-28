# Central private header (never tracked); legacy main/ remains accepted.
set(will_private_dir "")
set(will_private_path "${CMAKE_CURRENT_LIST_DIR}/../../../config/local/benchmarks/c61/main")
if(EXISTS "${will_private_path}/pair.h")
    if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/pair.h")
        message(FATAL_ERROR "Both central and legacy pair.h exist; keep only one")
    endif()
    set(will_private_dir "${will_private_path}")
endif()
idf_component_register(SRCS "suite.c" INCLUDE_DIRS "."
    PRIV_INCLUDE_DIRS ${will_private_dir} PRIV_REQUIRES esp_app_format esp_mm spi_flash will_wcode will_net will_runtime will_member esp_timer esp_wifi)
target_compile_definitions(${COMPONENT_LIB} PRIVATE BENCH_NODE=${BENCH_NODE})
