idf_component_register(SRCS "src/request.c" "src/response.c" "src/pending.c"
    "src/dispatch.c" "src/timeout.c" INCLUDE_DIRS "include" REQUIRES will_net will_common)
