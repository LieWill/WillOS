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
    "../../firmware/components/will_dsync"
    "../../firmware/components/will_dthread"
    "../../firmware/components/will_wcode"
    "../../firmware/components/will_wdsm"
    "../../firmware/components/will_telemetry")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(will_scope_cold)



if(NOT FIXTURE_NODE MATCHES "^[12]$" OR NOT EXISTS "${PAIR_DIR}/pair.h")
 message(FATAL_ERROR "Set FIXTURE_NODE and PAIR_DIR")
endif()
idf_component_get_property(WCODE_LIB will_wcode COMPONENT_LIB)
target_compile_definitions(${WCODE_LIB} PRIVATE WILL_SCOPE_COLD_BENCH=1)
if(FIXTURE_NODE STREQUAL "2")
 target_compile_definitions(${WCODE_LIB} PRIVATE WILL_SCOPE_COLD_REQUESTER=1)
endif()
idf_component_get_property(MAIN_LIB main COMPONENT_LIB)
target_compile_definitions(${MAIN_LIB} PRIVATE FIXTURE_NODE=${FIXTURE_NODE})
target_include_directories(${MAIN_LIB} PRIVATE "${PAIR_DIR}")
