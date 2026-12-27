set(runtime_probe "runtime_probe.c")
if(CONFIG_WILL_PMA_BUDDY)
    set(runtime_probe "buddy_radio.c")
endif()
idf_component_register(SRCS "bench_main.c" "bench_ip.c" "bench_profile.c" "selftest.c" "cluster.c" "${runtime_probe}"
    INCLUDE_DIRS "." PRIV_REQUIRES will_mmu will_wdsm will_net will_rpc will_runtime mbedtls esp_wifi esp_event esp_netif esp_timer nvs_flash lwip)
