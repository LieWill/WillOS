idf_component_register(SRCS "bench_main.c" "bench_ip.c" "bench_profile.c" "selftest.c" "cluster.c" "runtime_probe.c"
    INCLUDE_DIRS "." PRIV_REQUIRES will_net will_rpc will_runtime mbedtls esp_wifi esp_event esp_netif esp_timer nvs_flash lwip)
