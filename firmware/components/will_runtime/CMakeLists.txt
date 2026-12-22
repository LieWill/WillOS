idf_component_register(SRCS "src/runtime.c" INCLUDE_DIRS "include"
    REQUIRES will_dthread will_wdsm
    PRIV_REQUIRES will_wcode)
