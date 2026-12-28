# Central private header (never tracked); legacy main/ remains accepted.
set(will_private_dir "")
set(will_private_path "${CMAKE_CURRENT_LIST_DIR}/../../config/local/firmware/main")
if(EXISTS "${will_private_path}/wcp_local_profile.h")
    if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/wcp_local_profile.h")
        message(FATAL_ERROR "Both central and legacy wcp_local_profile.h exist; keep only one")
    endif()
    set(will_private_dir "${will_private_path}")
endif()
idf_component_register(SRCS "app_main.c" "wcp_profile.c"
    PRIV_INCLUDE_DIRS ${will_private_dir} PRIV_REQUIRES esp_hw_support esp_timer will_kernel will_mm will_telemetry
                  will_runtime will_net will_txn will_port)
