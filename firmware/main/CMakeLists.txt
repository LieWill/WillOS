idf_component_register(SRCS "app_main.c" "wcp_profile.c"
    PRIV_REQUIRES esp_hw_support esp_timer will_kernel will_mm will_telemetry
                  will_runtime will_net will_txn will_port)
