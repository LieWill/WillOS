cmake_minimum_required(VERSION 3.22.1)
include("${CMAKE_CURRENT_LIST_DIR}/../../config/project.cmake")
will_project_config()
set(EXTRA_COMPONENT_DIRS
    "../../firmware/components/will_kernel"
    "../../firmware/components/will_mmu"
    "../../firmware/components/will_mm"
    "../../firmware/components/will_common"
    "../../firmware/components/will_gaddr"
    "../../firmware/components/will_protocol"
    "../../firmware/components/will_net"
    "../../firmware/components/will_rpc"
    "../../firmware/components/will_member"
    "../../firmware/components/will_txn"
    "../../firmware/components/will_port"
    "../../firmware/components/will_sched"
    "../../firmware/components/will_runtime"
    "../../firmware/components/will_dthread"
    "../../firmware/components/will_dsync"
    "../../firmware/components/will_wcode"
    "../../firmware/components/will_wdsm"
    "../../firmware/components/will_telemetry")
option(WILL_P2_FOOTER_BENCH "Allow exact read-only experimental Footer partition" ON)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(will_wcode_hot_bench)


if(WILL_P2_FOOTER_BENCH)
 idf_component_get_property(WCODE_LIB will_wcode COMPONENT_LIB)
 target_compile_definitions(${WCODE_LIB} PRIVATE WILL_P2_FOOTER_BENCH=1 WILL_CODE_HOT_COMPARE=1)
endif()
