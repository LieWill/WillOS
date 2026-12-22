idf_component_register(SRCS "src/node.c" "src/membership.c" "src/heartbeat.c"
    "src/join.c" "src/view.c" "src/recovery.c" INCLUDE_DIRS "include" REQUIRES will_net)
