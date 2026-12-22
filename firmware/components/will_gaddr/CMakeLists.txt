idf_component_register(SRCS "src/address_space.c" "src/directory.c" "src/protocol.c"
                       INCLUDE_DIRS "include" REQUIRES will_common will_txn PRIV_REQUIRES will_mm soc)
