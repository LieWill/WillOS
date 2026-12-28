idf_component_register(SRCS "src/nvs.c" "src/transaction.c" "src/prepare.c" "src/commit.c"
    "src/abort.c" "src/conflict.c" "src/recovery.c" INCLUDE_DIRS "include" REQUIRES will_member PRIV_REQUIRES nvs_flash esp_timer will_port)
