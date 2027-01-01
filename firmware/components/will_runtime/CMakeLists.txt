idf_component_register(SRCS "src/runtime.c" "src/access.c" "src/pthread.c" "src/sync.c" INCLUDE_DIRS "include"
    REQUIRES will_dsync will_dthread will_wdsm will_wcode PRIV_REQUIRES esp_timer)
