idf_component_register(SRCS "src/transport.c" "src/wifi.c" "src/discovery.c"
    "src/packet.c" "src/reliable.c" "src/fragment.c" "src/flow_control.c"
    INCLUDE_DIRS "include" REQUIRES will_protocol esp_wifi
    PRIV_REQUIRES heap will_kernel esp_event esp_timer mbedtls nvs_flash will_port)
