idf_component_register(SRCS "src/wcp_adapter.c" "src/catalog.c" "src/elf.c" "src/integrity.c" "src/relocation.c" "src/cache.c" "src/mapping.c"
                       INCLUDE_DIRS "include" REQUIRES will_common will_rpc will_port PRIV_REQUIRES mbedtls)
